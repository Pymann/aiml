// build.cpp — see build.h (spec/68 §7).
#include "build.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "venv.h"
#include "optimize.h"

#include <array>
#include <fcntl.h>
#include <fnmatch.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <yaml-cpp/yaml.h>
#include <regex>

extern char** environ;

namespace fs = std::filesystem;

namespace aiml {
namespace build {

namespace {

const char* const kSchema = "exodus.project.config";   // F68-80: "…-1.0"

struct Failure {
    std::string what;
};

[[noreturn]] void refuse(const std::string& what) { throw Failure{what}; }

std::mutex outMutex;   // parallel compiles print whole lines (F68-112)

void say(const std::string& line) {
    std::lock_guard<std::mutex> lock(outMutex);
    std::cout << line << std::endl;
}

std::string scalar(const YAML::Node& n, const std::string& dflt = "") {
    return n && n.IsScalar() ? n.as<std::string>() : dflt;
}

bool flag(const YAML::Node& n, bool dflt) {
    if (!n || !n.IsScalar()) { return dflt; }
    try { return n.as<bool>(); } catch (const std::exception&) { return dflt; }
}

std::vector<std::string> strings(const YAML::Node& n) {
    std::vector<std::string> out;
    if (n && n.IsSequence()) {
        for (const auto& item : n) {
            if (item.IsScalar()) { out.push_back(item.as<std::string>()); }
        }
    }
    return out;
}

bool isVenvRoot(const fs::path& root) {
    std::ifstream in(root / "env");
    std::string first;
    bool venv = false;
    if (in) {
        if (std::getline(in, first)) { venv = first.rfind("# aiml venv", 0) == 0; }
    }
    return venv;
}

std::string which(const std::string& prog) {
    if (prog.find('/') != std::string::npos) {
        std::error_code ec;
        return fs::is_regular_file(prog, ec) && access(prog.c_str(), X_OK) == 0 ? prog : "";
    }
    const char* const path = std::getenv("PATH");
    if (path == nullptr) { return ""; }
    std::string all = path;
    size_t at = 0;
    while (at <= all.size()) {
        size_t end = all.find(':', at);
        if (end == std::string::npos) { end = all.size(); }
        std::string dir = all.substr(at, end - at);
        at = end + 1;
        if (!dir.empty()) {                                   // an empty entry names no directory
            fs::path cand = fs::path(dir) / prog;
            std::error_code ec;
            if (fs::is_regular_file(cand, ec) && access(cand.c_str(), X_OK) == 0) { return cand.string(); }
        }
    }
    return "";
}

// F68-21: $AIML, else $AIML_VENV/bin/aiml, else aiml from PATH.
std::string compilerFromEnv() {
    const char* const a = std::getenv("AIML");
    std::string ret_val{};
    if (a != nullptr && *a != 0) {
        ret_val = a;
    } else {
        const char* const v = std::getenv("AIML_VENV");
        if (v != nullptr && *v != 0) {
            ret_val = (fs::path(v) / "bin" / "aiml").string();
        } else {
            ret_val = which("aiml");
        }
    }
    return ret_val;
}

// F68-23: $AIML_VENV, else the venv the resolved compiler belongs to.
std::string venvRoot() {
    const char* const v = std::getenv("AIML_VENV");
    if (v != nullptr && *v != 0) { return v; }
    std::string comp = compilerFromEnv();
    if (!comp.empty()) {
        std::error_code ec;
        fs::path root = fs::weakly_canonical(fs::path(comp), ec).parent_path().parent_path();
        if (!ec && isVenvRoot(root)) { return root.string(); }
    }
    return "";
}

// F68-121/128: <venv>/assets/<project> of the venv a compiler binary lies in ("" when
// it lies in none or the venv has no package of this project) — the root that
// compiler scans.
std::string compilerVenvAssets(const std::string& compiler) {
    std::string ret_val = "";
    if (!compiler.empty()) {
        std::error_code ec;
        fs::path exe = fs::canonical(compiler, ec);
        if (!ec && exe.parent_path().filename() == "bin") {
            fs::path root = exe.parent_path().parent_path();
            if (isVenvRoot(root)) { ret_val = aiml::venv::projectAssetRoot(root.string()); }
        }
    }
    return ret_val;
}

// F68-100 / F68-2: exodus' cache — <venv>/__exodus_cache for an aiml in a venv,
// else $EXODUS_CACHE, else <working directory>/__exodus_cache.
fs::path cacheRoot() {
    std::error_code ec;
    return fs::weakly_canonical(fs::absolute(aiml::venv::exodusCacheDir()), ec);
}

// F68-85 / F68-101: __exodus_cache, then $AIML_VENV (it starts with $AIML), then
// $AIML; nothing else — $ORIGIN stays.
std::string expand(std::string s) {
    size_t at{};
    const std::string cacheWord = "__exodus_cache";
    if (s.find(cacheWord) != std::string::npos) {
        std::string root = cacheRoot().string();
        size_t from = 0;
        for (at = s.find(cacheWord, from); at != std::string::npos; at = s.find(cacheWord, from)) {
            s.replace(at, cacheWord.size(), root);
            from = at + root.size();
        }
    }
    for (at = s.find("$AIML_VENV"); at != std::string::npos; at = s.find("$AIML_VENV")) {
        std::string root = venvRoot();
        if (root.empty()) {
            refuse("$AIML_VENV cannot be resolved: no AIML_VENV set and the compiler belongs to "
                   "no venv — activate one with `. <venv>/env` (spec/68 F68-23)");
        }
        s.replace(at, 10, root);
    }
    for (at = s.find("$AIML"); at != std::string::npos; at = s.find("$AIML")) {
        std::string comp = compilerFromEnv();
        if (comp.empty()) {
            refuse("$AIML cannot be resolved: no AIML set and no aiml on PATH — activate a venv "
                   "with `. <venv>/env` (spec/68 F68-23)");
        }
        s.replace(at, 5, comp);
    }
    return s;
}

bool nonEmpty(const YAML::Node& n) {
    return n && !n.IsNull() && ((n.IsSequence() || n.IsMap()) ? n.size() > 0 : true);
}

std::string show(const std::vector<std::string>& cmd) {
    std::string line = "  $";
    for (const std::string& a : cmd) { line += " " + a; }
    return line;
}

// F68-86/112: a program run without a shell.  posix_spawn rather than fork, so that
// compiles started from several threads are safe; the environment is built here, in
// the caller.  `quiet` sends the program's stderr to /dev/null (apt-get's „E: Unable
// to locate" for a package the mirror dropped is not an error of the build).
int32_t spawnWait(const std::vector<std::string>& args, const std::vector<std::string>& envAdd,
              const std::string& cwd, bool quiet, std::string* out = nullptr) {
    std::map<std::string, std::string> env;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        std::string kv = *e;
        const size_t eq = kv.find('=');
        if (eq != std::string::npos) { env[kv.substr(0, eq)] = kv.substr(eq + 1); }
    }
    for (const std::string& kv : envAdd) {
        const size_t eq = kv.find('=');
        if (eq != std::string::npos) { env[kv.substr(0, eq)] = kv.substr(eq + 1); }
    }
    std::vector<std::string> envStore;
    for (const auto& kv : env) { envStore.push_back(kv.first + "=" + kv.second); }
    std::vector<char*> envp;
    std::vector<char*> argv;
    for (std::string& s : envStore) { envp.push_back(s.data()); }
    envp.push_back(nullptr);
    std::vector<std::string> argStore = args;
    for (std::string& s : argStore) { argv.push_back(s.data()); }
    argv.push_back(nullptr);

    // posix_spawnp searches PATH of THIS process; the configuration's env may set
    // another PATH, so the program is resolved against the child's PATH first.
    std::string prog = args[0];
    if (prog.find('/') == std::string::npos) {
        auto it = env.find("PATH");
        if (it != env.end()) {
            size_t at = 0;
            const std::string& all = it->second;
            while (at <= all.size()) {
                size_t end = all.find(':', at);
                if (end == std::string::npos) { end = all.size(); }
                std::string dir = all.substr(at, end - at);
                at = end + 1;
                // An empty entry names no directory.
                const fs::path cand = dir.empty() ? fs::path() : fs::path(dir) / prog;
                if (!cand.empty() && access(cand.c_str(), X_OK) == 0) { prog = cand.string(); break; }
            }
        }
    }

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) { return 127; }
    int32_t setup = 0;   // the first failed file action; posix_spawn then is not called
    std::array<int32_t, 2> fds = {-1, -1};
    if (out != nullptr) {
        if (pipe(fds.data()) != 0) { static_cast<void>(posix_spawn_file_actions_destroy(&fa)); return 127; }
        setup |= posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
        setup |= posix_spawn_file_actions_addclose(&fa, fds[0]);
        setup |= posix_spawn_file_actions_addclose(&fa, fds[1]);
    }
    if (quiet) { setup |= posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0); }
    std::string oldCwd;
    // posix_spawn_file_actions_addchdir_np is glibc ≥ 2.29; cwd is only used for
    // one-off steps (apt-get, git, setup commands), never from several threads.
    if (!cwd.empty()) {
        std::error_code ec;
        oldCwd = fs::current_path(ec).string();
        if (chdir(cwd.c_str()) != 0) { static_cast<void>(posix_spawn_file_actions_destroy(&fa)); return 127; }
    }
    pid_t pid = 0;
    const int32_t rc = setup != 0 ? setup : posix_spawn(&pid, prog.c_str(), &fa, nullptr, argv.data(), envp.data());
    if (!oldCwd.empty()) { static_cast<void>(chdir(oldCwd.c_str())); }
    static_cast<void>(posix_spawn_file_actions_destroy(&fa));
    if (out != nullptr) { static_cast<void>(close(fds[1])); }
    if (rc != 0) {
        if (out != nullptr) { static_cast<void>(close(fds[0])); }
        return 127;
    }
    if (out != nullptr) {
        std::array<char, 4096> buf{};
        ssize_t n{};
        for (n = read(fds[0], buf.data(), sizeof buf); n > 0; n = read(fds[0], buf.data(), sizeof buf)) { out->append(buf.data(), static_cast<size_t>(n)); }
        static_cast<void>(close(fds[0]));
    }
    int32_t status = 0;
    while (waitpid(pid, &status, 0) < 0 && aiml::rt::last_error() == EINTR) {}
    if (WIFEXITED(status)) { return WEXITSTATUS(status); }
    return 128;
}

void run(const std::vector<std::string>& cmd, const std::vector<std::string>& env,
         const std::string& what) {
    say(show(cmd));
    const int32_t rc = spawnWait(cmd, env, "", false);
    if (rc == 127) { refuse(what + ": '" + cmd[0] + "' could not be run (not on PATH?)"); }
    if (rc != 0) { refuse(what + " failed (exit " + std::to_string(rc) + ")"); }
}

// ── sources: paths and glob patterns, `**` as in exodus (pathlib) ─────────

void globInto(const fs::path& base, const std::vector<std::string>& segs, size_t i,
              std::vector<std::string>& out) {
    std::error_code ec;
    if (i == segs.size()) {
        if (fs::is_regular_file(base, ec)) { out.push_back(base.lexically_normal().string()); }
        return;
    }
    const std::string& seg = segs[i];
    if (seg == "**") {
        globInto(base, segs, i + 1, out);                      // zero directories
        if (!fs::is_directory(base.empty() ? "." : base, ec)) { return; }
        for (const auto& ent : fs::directory_iterator(base.empty() ? "." : base, ec)) {
            std::string name = ent.path().filename().string();
            if (name.empty() || name[0] == '.') { continue; }
            if (ent.is_directory(ec) && !ent.is_symlink(ec)) { globInto(base / name, segs, i, out); }
        }
        return;
    }
    if (seg.find_first_of("*?[") == std::string::npos) {
        globInto(base / seg, segs, i + 1, out);
        return;
    }
    fs::path dir = base.empty() ? fs::path(".") : base;
    if (!fs::is_directory(dir, ec)) { return; }
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        std::string name = ent.path().filename().string();
        if (name.empty() || (name[0] == '.' && seg[0] != '.')) { continue; }
        if (fnmatch(seg.c_str(), name.c_str(), 0) == 0) { globInto(base / name, segs, i + 1, out); }
    }
}

// Sources are paths, or glob patterns as exodus took them (relative to the working
// directory, F68-80).  A pattern that matches nothing adds nothing, as in exodus
// (F68-81); a path that is not there is an error.
// `__exodus_cache` at the start of one is the cache (F68-101); with `strict` (a build,
// which has fetched the packages by then) a pattern in there has to match.
bool namesCache(const std::string& source) { return source.find("__exodus_cache") != std::string::npos; }

std::vector<std::string> resolveSources(const std::vector<std::string>& patterns, bool strict) {
    std::vector<std::string> out;
    for (const std::string& written : patterns) {
        const std::string p = expand(written);
        if (p.find_first_of("*?[") == std::string::npos) {
            std::error_code ec;
            if (!fs::is_regular_file(p, ec)) { refuse("the source '" + p + "' is not there"); }
            out.push_back(fs::path(p).lexically_normal().string());
            continue;
        }
        std::vector<std::string> segs;
        std::stringstream ss(p);
        std::string seg;
        while (std::getline(ss, seg, '/')) {
            if (!seg.empty() && seg != ".") { segs.push_back(seg); }
        }
        std::vector<std::string> found;
        globInto(p[0] == '/' ? fs::path("/") : fs::path(), segs, 0, found);
        if (strict && found.empty() && namesCache(written)) {
            refuse("the source pattern '" + written + "' matches nothing in " + cacheRoot().string() +
                   " — is its package in git_packages or apt_packages? (spec/68 F68-81)");
        }
        out.insert(out.end(), found.begin(), found.end());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// F68-114…F68-116: a version pin — an object of comparisons, all of which must hold.
struct Pin {
    std::string kind;    // "compiler" | "dependency"
    std::string name;    // "aiml" for the compiler, else the dependency's name
    std::vector<std::pair<std::string, std::string>> ops;   // (eq|gt|ge|lt|le, version as written)
};

// F68-83: out/<name>/<src>; a source outside the working directory (a package's) lies under
// its absolute path without the leading '/'.
fs::path objectBase(const fs::path& dir, const std::string& src) {
    return dir / fs::path(src).lexically_normal().relative_path();
}

bool isCSource(const std::string& ext) { return ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx"; }

struct AptPkg {
    std::string name;
    std::string version;
    std::string arch;
    std::string digest;
    bool required = true;
};

struct GitPkg {
    std::string name;
    std::string repo;
    std::string ref;
    std::string digest;
    std::vector<std::vector<std::string>> setup;
    bool required = true;
};

struct Config {
    std::string file;
    std::string name;
    std::string outputType;
    std::vector<Pin> pins;
    std::vector<std::string> dependencies;   // names; `--all` builds by them (F68-199)
    std::vector<std::string> sources;
    std::vector<std::string> linkerFlags;
    std::vector<std::string> libraries;
    std::vector<std::string> libraryPaths;
    std::vector<std::string> assets;
    std::vector<std::string> includes;
    std::vector<std::string> defines;
    std::vector<std::string> aimlDefines;   // spec/72 F72-1: --define=<name>=<JSON>
    std::string compiler;
    std::string linker;
    std::string script;
    std::string mapFile;
    std::vector<std::string> compilerFlags;
    std::vector<std::string> warnings;
    std::string langStd;
    std::string optimization = "0";
    bool debug = true;
    bool werror = false;
    bool rpath = true;
    bool inCwd = false;
    int32_t jobs = 0;
    std::vector<std::string> env;   // K=V, expanded
    std::map<std::string, std::string> hooks;   // stage → .aiml file
    bool schemedModel = false;          // spec/77: schemed_model present → run the bundled generator
    std::string schemedOutDir;          // optional schemed_model_out_dir (generator default: generated/)
    std::vector<AptPkg> apt;
    std::vector<GitPkg> git;
    std::string entrypoint;   // spec/75: a launch script, run by `aiml build --run` after the build
};

// F68-116: dot-separated non-negative integers, a leading `v` dropped.  false for
// anything else (`1.0-rc1`, `latest`, a sha, `git-<sha>`).
bool parseVersion(std::string text, std::vector<unsigned long>& out) {
    out.clear();
    if (!text.empty() && (text[0] == 'v' || text[0] == 'V')) { text.erase(0, 1); }
    if (text.empty()) { return false; }
    std::string seg;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '.') {
            if (seg.empty() || seg.size() > 9) { return false; }
            out.push_back(std::stoul(seg));
            seg.clear();
        } else if (aiml::ascii_isdigit(static_cast<unsigned char>(text[i])) != 0) {
            seg += text[i];
        } else {
            return false;
        }
    }
    return true;
}

// Segment by segment, a missing segment counts as 0 (F68-116).
int32_t compareVersions(const std::vector<unsigned long>& a, const std::vector<unsigned long>& b) {
    const size_t n = std::max(a.size(), b.size());
    int32_t ret_val{};
    bool ret_found = false;
    for (size_t i = 0; i < n; ++i) {
        const uintptr_t x = i < a.size() ? a[i] : 0;
        const uintptr_t y = i < b.size() ? b[i] : 0;
        if (x != y) { ret_val = x < y ? -1 : 1; ret_found = true; break; }
    }
    if (!ret_found) {
        ret_val = 0;
    }
    return ret_val;
}

bool admits(const Pin& pin, const std::vector<unsigned long>& v) {
    for (const auto& op : pin.ops) {
        std::vector<unsigned long> w;
        static_cast<void>(parseVersion(op.second, w));
        const int32_t c = compareVersions(v, w);
        if (op.first == "eq" && c != 0) { return false; }
        if (op.first == "gt" && c <= 0) { return false; }
        if (op.first == "ge" && c < 0) { return false; }
        if (op.first == "lt" && c >= 0) { return false; }
        if (op.first == "le" && c > 0) { return false; }
    }
    return true;
}

std::string showPin(const Pin& pin) {
    std::string out = "{";
    for (size_t i = 0; i < pin.ops.size(); ++i) {
        out += (i != 0 ? ", " : "") + pin.ops[i].first + " " + pin.ops[i].second;
    }
    return out + "}";
}

// F68-115: a range is an object of eq/gt/ge/lt/le; `eq` stands alone; a bare string,
// an unknown key, a version F68-116 cannot read and a range that admits nothing are
// errors in the configuration.
Pin readPin(const YAML::Node& n, const std::string& file, const std::string& kind,
            const std::string& name) {
    const std::string where = file + ": the version pin of " + kind + " " + name;
    if (!n.IsMap()) {
        refuse(where + " must be an object of eq/gt/ge/lt/le, e.g. { \"ge\": \"1.0.2.7\" } "
               "(a bare string is no shorthand, spec/68 F68-115)");
    }
    Pin pin{kind, name, {}};
    static const std::array<const char*, 5> order = {"eq", "gt", "ge", "lt", "le"};
    for (const auto& kv : n) {
        std::string key = kv.first.as<std::string>();
        if (std::find(std::begin(order), std::end(order), key) == std::end(order)) {
            refuse(where + ": unknown key '" + key + "' — allowed are eq, gt, ge, lt, le (spec/68 F68-115)");
        }
    }
    for (const char* key : order) {
        if (!n[key]) { continue; }
        std::string v = scalar(n[key]);
        std::vector<unsigned long> parsed;
        if (!parseVersion(v, parsed)) {
            refuse(where + ": '" + v + "' is no version — dot-separated numbers, e.g. 1.0.2.7 (spec/68 F68-116)");
        }
        pin.ops.emplace_back(key, v);
    }
    if (pin.ops.empty()) { refuse(where + " is empty (spec/68 F68-115)"); }
    if (n["eq"] && pin.ops.size() > 1) { refuse(where + ": eq stands alone (spec/68 F68-115)"); }
    // Empty range: the highest lower bound against the lowest upper bound.
    std::vector<unsigned long> lo;
    std::vector<unsigned long> hi;
    std::vector<unsigned long> w;
    bool haveLo = false;
    bool haveHi = false;
    bool loStrict = false;
    bool hiStrict = false;
    for (const auto& op : pin.ops) {
        static_cast<void>(parseVersion(op.second, w));
        if (op.first == "gt" || op.first == "ge") {
            const int32_t c = haveLo ? compareVersions(w, lo) : 1;
            if (c > 0 || (c == 0 && op.first == "gt")) { lo = w; loStrict = op.first == "gt"; haveLo = true; }
        } else if (op.first == "lt" || op.first == "le") {
            const int32_t c = haveHi ? compareVersions(w, hi) : -1;
            if (c < 0 || (c == 0 && op.first == "lt")) { hi = w; hiStrict = op.first == "lt"; haveHi = true; }
        } else {
            // No other case.
        }
    }
    if (haveLo && haveHi) {
        const int32_t c = compareVersions(lo, hi);
        if (c > 0 || (c == 0 && (loStrict || hiStrict))) {
            refuse(where + " admits no version: " + showPin(pin) + " (spec/68 F68-115)");
        }
    }
    return pin;
}

// The first line of a file, trimmed; "" when it is not there.
std::string firstLine(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::string ret_val = "";
    bool have_line = false;
    if (in) { have_line = static_cast<bool>(std::getline(in, line)); }
    if (have_line) {
        while (!line.empty() && aiml::ascii_isspace(static_cast<unsigned char>(line.back())) != 0) { line.pop_back(); }
        size_t at = 0;
        while (at < line.size() && aiml::ascii_isspace(static_cast<unsigned char>(line[at])) != 0) { ++at; }
        ret_val = line.substr(at);
    }
    return ret_val;
}

// spec/72 F72-1: a define's value as JSON — what `--define` reads back.
std::string toJson(const YAML::Node& n) {
    if (!n || n.IsNull()) { return "null"; }
    if (n.IsSequence()) {
        std::string out = "[";
        for (size_t i = 0; i < n.size(); ++i) { out += (i != 0 ? "," : "") + toJson(n[i]); }
        return out + "]";
    }
    if (n.IsMap()) {
        std::string out = "{";
        bool first = true;
        for (auto it = n.begin(); it != n.end(); ++it) {
            out += (first ? "" : ",") + toJson(YAML::Node(it->first.Scalar())) + ":" + toJson(it->second);
            first = false;
        }
        return out + "}";
    }
    const std::string& s = n.Scalar();
    if (n.Tag() != "!") {   // plain: a bool or a number stays as it is
        static const std::regex num(R"(^[-+]?([0-9]+\.?[0-9]*|\.[0-9]+)([eE][-+]?[0-9]+)?$)");
        if (s == "true" || s == "false" || s == "null" || std::regex_match(s, num)) { return s; }
    }
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; }
        if (c == '\n') { out += "\\n"; continue; }
        out += c;
    }
    return out + "\"";
}

// F68-135: `src` laid over `dst` — objects key by key at every depth, the rest replaced.
void mergeInto(YAML::Node dst, const YAML::Node& src) {
    for (auto it = src.begin(); it != src.end(); ++it) {
        const std::string key = it->first.Scalar();
        YAML::Node here = dst[key];
        if (here && here.IsMap() && it->second.IsMap()) { mergeInto(here, it->second); }
        else { dst[key] = YAML::Clone(it->second); }
    }
}

// F68-135: the configuration with its `extends` chain resolved.
YAML::Node loadMerged(const std::string& file, std::vector<std::string>& chain) {
    std::error_code ec;
    const std::string canon = fs::weakly_canonical(fs::absolute(file), ec).string();
    if (std::find(chain.begin(), chain.end(), canon) != chain.end()) {
        std::string ring;
        for (const auto& c : chain) { ring += c + " -> "; }
        refuse("extends forms a cycle: " + ring + canon + " (spec/68 F68-135)");
    }
    chain.push_back(canon);
    YAML::Node d;
    try {
        d = YAML::LoadFile(file);   // JSON is YAML
    } catch (const std::exception& e) {
        refuse(file + ": " + e.what());
    }
    if (!d.IsMap()) { refuse(file + " is no project file"); }
    const std::string parent = scalar(d["extends"]);
    if (parent.empty()) { return d; }
    const fs::path base = fs::path(file).parent_path() / parent;
    if (!fs::is_regular_file(base, ec)) {
        refuse(file + ": extends '" + parent + "', which is not there (" + base.string() + ")");
    }
    YAML::Node merged = YAML::Clone(loadMerged(base.string(), chain));
    static_cast<void>(merged.remove("extends"));                      // neither is inherited
    static_cast<void>(merged.remove("abstract"));
    YAML::Node own = YAML::Clone(d);
    static_cast<void>(own.remove("extends"));
    mergeInto(merged, own);
    return merged;
}

bool isAbstract(const YAML::Node& d) { return d["abstract"] && scalar(d["abstract"]) == "true"; }

void fetchPackages(const Config& c);

// `building`: the packages are fetched before the sources are looked up, since a source may
// be a package's file (F68-101).
Config load(const std::string& file, bool building = false) {
    std::vector<std::string> chain;
    YAML::Node d = loadMerged(file, chain);
    if (isAbstract(d)) {
        refuse(file + " is abstract — build a configuration that extends it (spec/68 F68-136)");
    }
    Config c;
    c.file = file;
    c.name = scalar(d["name"]);
    if (c.name.empty()) { refuse(file + " has no \"name\""); }

    // F68-82: what no build step here can do, refused by name.
    c.outputType = scalar(d["output_type"], "executable");
    if (c.outputType != "executable" && c.outputType != "shared_lib" && c.outputType != "wasm" &&
        c.outputType != "static_lib") {
        refuse(file + ": output_type '" + c.outputType + "' is none that `aiml build` knows "
               "(executable, shared_lib, static_lib, wasm — spec/68 F68-81)");
    }
    const bool wasm = c.outputType == "wasm";
    if (nonEmpty(d["conan_packages"])) {
        refuse(file + ": conan_packages — `aiml build` fetches apt and git packages, not Conan "
               "packages (spec/68 F68-82)");
    }

    // §7.2 / §7.3: the packages, read here and fetched before anything is built.
    const YAML::Node aptNode = d["apt_packages"];
    if (aptNode && aptNode.IsSequence()) {
        for (const auto& p : aptNode) {
            AptPkg a;
            a.name = scalar(p["name"]);
            a.version = scalar(p["version"]);
            a.arch = scalar(p["arch"], "amd64");
            a.digest = scalar(p["digest"]);
            a.required = flag(p["required"], true);
            if (a.name.empty() || a.version.empty()) {
                refuse(file + ": an apt_packages entry needs \"name\" and \"version\" (spec/68 F68-100)");
            }
            c.apt.push_back(a);
        }
    }
    const YAML::Node gitNode = d["git_packages"];
    if (gitNode && gitNode.IsSequence()) {
        for (const auto& p : gitNode) {
            GitPkg g;
            g.name = scalar(p["name"]);
            g.repo = scalar(p["repo"]);
            g.ref = scalar(p["ref"], "HEAD");
            g.digest = scalar(p["digest"]);
            g.required = flag(p["required"], true);
            if (p["setup_commands"] && p["setup_commands"].IsSequence()) {
                for (const auto& cmd : p["setup_commands"]) { g.setup.push_back(strings(cmd)); }
            }
            if (g.name.empty() || g.repo.empty()) {
                refuse(file + ": a git_packages entry needs \"name\" and \"repo\" (spec/68 F68-105)");
            }
            c.git.push_back(g);
        }
    }

    const std::vector<std::string> written = strings(d["sources"]);
    if (building && std::any_of(written.begin(), written.end(), namesCache)) { fetchPackages(c); }
    const std::vector<std::string> sourceList = resolveSources(written, building);
    for (const std::string& src : sourceList) {
        std::string ext = fs::path(src).extension().string();
        if (ext != ".aiml" && ext != ".o" && !isCSource(ext)) {
            refuse(file + ": the source '" + src + "' is neither .aiml, .o nor C/C++ (.c .cc .cpp "
                   ".cxx) — spec/68 F68-82");
        }
        // F68-88: a native object does not link into a wasm module.
        if (wasm && ext == ".o") {
            refuse(file + ": the source '" + src + "' is a native object — a wasm build links "
                   "only what the compiler emits for wasm32 (spec/68 F68-88)");
        }
        c.sources.push_back(src);
    }
    if (c.sources.empty()) { refuse(file + " names no sources"); }

    // F68-87: hooks are aiml, run by the JIT.
    for (const char* stage : {"pre_compilation", "pre_linkage", "post_linkage"}) {
        std::string hook = scalar(d[stage]);
        if (hook.empty()) { continue; }
        if (fs::path(hook).extension() != ".aiml") {
            refuse(file + ": the " + stage + " hook '" + hook +
                   "' is no aiml file — port it to an .aiml hook, run by the JIT (spec/68 F68-87)");
        }
        std::error_code ec;
        if (!fs::is_regular_file(hook, ec)) {
            refuse(file + ": the " + std::string(stage) + " hook '" + hook + "' is not there");
        }
        c.hooks[stage] = hook;
    }

    // spec/77: schemed_model → the bundled schema→model generator runs as an implicit
    // pre_compilation hook (before any user pre_compilation hook). The generator reads the
    // schema list from this very config via AIML_BUILD_CONFIG; here we only detect its presence.
    {
        YAML::Node sm = d["schemed_model"];
        if (sm) {
            if (!sm.IsSequence() || sm.size() == 0) {
                refuse(file + ": 'schemed_model' must be a non-empty list of schema files "
                       "(each a path or { file, out, type }) — spec/77");
            }
            c.schemedModel = true;
            c.schemedOutDir = scalar(d["schemed_model_out_dir"]);
        }
    }

    YAML::Node comp = d["compiler"];
    YAML::Node link = d["linker"];
    bool hasC = false;
    for (const std::string& s : c.sources) { hasC = hasC || isCSource(fs::path(s).extension().string()); }
    c.compiler = expand(scalar(comp ? comp["name"] : YAML::Node(), hasC ? "cc" : "$AIML"));
    if (comp) {
        const std::vector<std::string> compFlags = strings(comp["flags"]);
        for (const std::string& f : compFlags) { c.compilerFlags.push_back(expand(f)); }
        c.langStd = scalar(comp["lang_standard"]);
    }
    c.optimization = scalar(d["optimization"], "0");
    c.debug = flag(d["debug"], true);
    c.werror = flag(d["werror"], false);
    const YAML::Node warningsNode = d["warnings"];
    if (warningsNode && warningsNode.IsSequence()) { c.warnings = strings(warningsNode); }
    else { c.warnings = {"all", "extra"}; }
    const YAML::Node jobsNode = d["jobs"];
    if (jobsNode && jobsNode.IsScalar()) {
        try { c.jobs = jobsNode.as<int>(); } catch (const std::exception&) {}
    }
    // F68-114: the pins.  compiler.version for the compiler, version of a dependency for
    // a neighbour; of the rest only the names count, for the order of --all.  A key that is absent
    // or explicitly null is no pin (F68-115): exodus writes compiler.version: null when
    // the compiler is unpinned, and yaml-cpp reports that null node as defined.
    if (comp) {
        const YAML::Node compVersion = comp["version"];
        if (compVersion && !compVersion.IsNull()) {
            c.pins.push_back(readPin(compVersion, file, "compiler", "aiml"));
        }
    }
    const YAML::Node depsNode = d["dependencies"];
    if (depsNode && depsNode.IsSequence()) {
        for (const auto& dep : depsNode) {
            if (dep.IsMap() && !scalar(dep["name"]).empty()) { c.dependencies.push_back(scalar(dep["name"])); }
            if (!dep.IsMap() || !dep["version"] || dep["version"].IsNull()) { continue; }
            std::string dn = scalar(dep["name"]);
            if (dn.empty()) { refuse(file + ": a dependency with a version pin has no \"name\""); }
            c.pins.push_back(readPin(dep["version"], file, "dependency", dn));
        }
    }

    // F68-88: emscripten links a wasm build — $EMCC, else em++ from PATH.  em++
    // (not emcc) is the C++ driver: the runtime and the compiler's emitted code
    // are C++-ABI, and since emsdk 6.0 emcc no longer links C++ implicitly
    // (it errors "undefined C++ symbols — try em++ or -sDEFAULT_TO_CXX").
    std::string defaultLinker = "cc";
    if (wasm) {
        const char* const em = std::getenv("EMCC");
        defaultLinker = em != nullptr && *em != 0 ? em : "em++";
    }
    if (c.outputType == "static_lib") { defaultLinker = "ar"; }     // F68-113
    c.linker = expand(scalar(link ? link["name"] : YAML::Node(), defaultLinker));
    if (link) {
        const std::vector<std::string> linkFlags = strings(link["flags"]);
        for (const std::string& f : linkFlags) { c.linkerFlags.push_back(expand(f)); }
        c.libraries = strings(link["libraries"]);
        const std::vector<std::string> linkPaths = strings(link["library_paths"]);
        for (const std::string& p : linkPaths) { c.libraryPaths.push_back(expand(p)); }
        c.rpath = flag(link["rpath"], true);
        if (!scalar(link["script"]).empty()) { c.script = expand(scalar(link["script"])); }
        if (!scalar(link["map_file"]).empty()) { c.mapFile = expand(scalar(link["map_file"])); }
    }
    const std::vector<std::string> assetDirs = strings(d["asset_directories"]);
    for (const std::string& p : assetDirs) { c.assets.push_back(expand(p)); }
    const std::vector<std::string> searchPaths = strings(d["search_paths"]);
    for (const std::string& p : searchPaths) { c.includes.push_back("-I" + expand(p)); }
    const YAML::Node definesNode = d["defines"];
    if (definesNode && definesNode.IsMap()) {
        for (const auto& kv : definesNode) {
            std::string k = kv.first.as<std::string>();
            std::string v = scalar(kv.second);
            c.defines.push_back(v.empty() ? "-D" + k : "-D" + k + "=" + v);
            c.aimlDefines.push_back("--define=" + k + "=" + toJson(kv.second));   // spec/72 F72-1
        }
    }
    c.inCwd = flag(d["artifact_in_cwd"], false);
    const YAML::Node envNode = d["env"];
    if (envNode && envNode.IsMap()) {
        for (const auto& kv : envNode) {
            c.env.push_back(kv.first.as<std::string>() + "=" + expand(scalar(kv.second)));
        }
    }
    c.entrypoint = expand(scalar(d["entrypoint"]));   // spec/75 F75-1
    return c;
}

std::string safeName(const std::string& name) {
    std::string out;
    for (char ch : name) { out += (aiml::ascii_isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '-' || ch == '_' || ch == '.') ? ch : '_'; }
    return out.empty() ? "project" : out;
}

// ── §7.2: apt packages ────────────────────────────────────────────────────

std::vector<fs::path> debsIn(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    std::vector<fs::path> ret_val{};
    if (!fs::is_directory(dir, ec)) {
        ret_val = std::move(out);
    } else {
        for (const auto& ent : fs::directory_iterator(dir, ec)) {
            if (ent.path().extension() == ".deb") { out.push_back(ent.path()); }
        }
        std::sort(out.begin(), out.end());
        ret_val = std::move(out);
    }
    return ret_val;
}

// F68-100a: dpkg-deb -x, else ar x + tar -xf data.tar.*.
void unpackDeb(const fs::path& deb, const fs::path& payload, const std::string& what) {
    std::error_code ec;
    fs::create_directories(payload, ec);
    if (!which("dpkg-deb").empty()) {
        if (spawnWait({"dpkg-deb", "-x", deb.string(), payload.string()}, {}, "", false) == 0) { return; }
        refuse(what + ": dpkg-deb -x " + deb.string() + " failed");
    }
    fs::path tmp = payload.parent_path() / "_unpack";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    if (spawnWait({"ar", "x", fs::absolute(deb).string()}, {}, tmp.string(), false) != 0) {
        refuse(what + ": neither dpkg-deb nor `ar x` could unpack " + deb.string());
    }
    fs::path data;
    for (const auto& ent : fs::directory_iterator(tmp, ec)) {
        if (ent.path().filename().string().rfind("data.tar", 0) == 0) { data = ent.path(); }
    }
    if (data.empty()) { refuse(what + ": " + deb.string() + " has no data.tar member"); }
    if (spawnWait({"tar", "-xf", data.string(), "-C", payload.string()}, {}, "", false) != 0) {
        refuse(what + ": tar could not unpack " + data.string());
    }
    fs::remove_all(tmp, ec);
}

// One package present in the cache, or fetched there (F68-100…100c).  false: an
// optional package that could not be fetched (skipped, said).  A fetch goes to a
// directory of its own and replaces the cached entry only once it is verified and
// unpacked: a failed fetch leaves the cache as it was (F68-100b).
bool ensureApt(const AptPkg& p, const fs::path& cache) {
    static const char* const kLaunchpad = "https://launchpad.net/ubuntu/+archive/primary/+files";
    const std::string what = p.name + ":" + p.arch + "=" + p.version;
    fs::path dir = cache / "apt" / p.name / p.arch / p.version;
    std::error_code ec;
    std::vector<fs::path> debs = debsIn(dir / "_download");
    bool stale = false;
    if (fs::is_directory(dir / "payload", ec) && !debs.empty()) {
        std::string got = venv::sha256File(debs.front().string());
        if (p.digest.empty() || got == p.digest) {
            if (p.digest.empty()) {
                say("  apt " + what + " has no digest — pin \"digest\": \"" + got + "\" (spec/68 F68-100b)");
            }
            return true;
        }
        stale = true;
        say("  apt " + what + ": the cached .deb has sha256 " + got + ", not the pinned " + p.digest +
            " — fetching the pinned one");
    }
    fs::path work = dir.parent_path() / ("." + p.version + ".fetch." + std::to_string(getpid()));
    fs::path dl = work / "_download";
    fs::remove_all(work, ec);
    fs::create_directories(dl, ec);
    if (ec) { refuse("cannot make " + dl.string() + ": " + ec.message()); }
    auto keep = stale ? std::string(" — the cached entry " + dir.string() + " is left as it was") : std::string();

    // The mirror first: fast, and apt-get download needs no root.
    std::string fromWhere;
    if (!which("apt-get").empty()) {
        const int32_t rc = spawnWait({"apt-get", "download", what}, {}, dl.string(), true);
        if (rc == 0 && !debsIn(dl).empty()) { fromWhere = "the mirror"; }
    }
    std::string tried = "apt-get download " + what;
    if (fromWhere.empty()) {
        const char* const baseEnv = std::getenv("AIML_DEB_URL");
        std::string base = baseEnv != nullptr && *baseEnv != 0 ? baseEnv : kLaunchpad;
        while (!base.empty() && base.back() == '/') { base.pop_back(); }
        std::string bare = p.version.find(':') == std::string::npos ? p.version : p.version.substr(p.version.find(':') + 1);
        std::vector<std::string> arches = {p.arch};
        if (p.arch != "all") { arches.push_back("all"); }
        for (const std::string& a : arches) {
            std::string fname = p.name + "_" + bare + "_" + a + ".deb";
            std::string url = base + "/" + fname;
            std::string err;
            if (venv::download(url, (dl / fname).string(), err)) { fromWhere = url; break; }
            fs::remove(dl / fname, ec);
            tried += ", " + url;
        }
    }
    // F68-100e: kontor last.  A third-party pin (apt.llvm.org snapshots above all)
    // falls out of both the mirror index and Launchpad's Ubuntu archive once it is
    // superseded — but a release once fetched it and seeded kontor's generic store
    // with it, a durable, content-addressed copy that every later build can read.
    // Only this download carries KONTOR_TOKEN (kontorAuth); the mirror and Launchpad
    // fetches above never do (F68-63).  It verifies kontor's CA (AIML_WSS_CA).
    // Addressed by the pin's sha256 (content-addressed): URL-safe where a Debian
    // version is not (epoch ':', '~', '+'), and reusable — the same .deb is one
    // blob across releases and configs.  A pin without a digest cannot be looked
    // up this way (and the mirror/archive were its only sources anyway).
    if (fromWhere.empty() && !p.digest.empty()) {
        const char* kurl = std::getenv("AIML_KONTOR_URL");
        if (kurl == nullptr || *kurl == 0) { kurl = std::getenv("KONTOR_URL"); }
        if (kurl != nullptr && *kurl != 0) {
            std::string base = kurl;
            while (!base.empty() && base.back() == '/') { base.pop_back(); }
            std::string url = base + "/generic/apt/" + p.name + "/" + p.arch + "/" + p.digest + ".deb";
            std::string fname = p.name + "_" + p.arch + ".deb";
            std::string err;
            if (venv::download(url, (dl / fname).string(), err, /*kontorAuth=*/true)) { fromWhere = "kontor " + url; }
            else { fs::remove(dl / fname, ec); tried += ", " + url; }
        }
    }
    if (fromWhere.empty()) {
        fs::remove_all(work, ec);
        if (!p.required) {
            say("  apt " + what + " (optional) is not to be had — skipped (tried " + tried + ")" + keep);
            return false;
        }
        refuse("the apt package " + what + " is in neither the mirror, the archive nor kontor (tried " +
               tried + ") — spec/68 F68-100c/100e" + keep);
    }
    fs::path deb = debsIn(dl).front();
    std::string got = venv::sha256File(deb.string());
    if (!p.digest.empty() && got != p.digest) {
        fs::remove_all(work, ec);
        refuse("the apt package " + what + " from " + fromWhere + " has sha256 " + got +
               ", but the configuration pins " + p.digest + " — nothing unpacked (spec/68 F68-100b)" + keep);
    }
    unpackDeb(deb, work / "payload", "apt " + what);
    fs::remove_all(dir, ec);
    fs::rename(work, dir, ec);
    if (ec) { refuse("cannot move the fetched " + what + " to " + dir.string() + ": " + ec.message()); }
    say("  apt " + what + " from " + fromWhere);
    if (p.digest.empty()) {
        say("  apt " + what + " has no digest — pin \"digest\": \"" + got + "\" (spec/68 F68-100b)");
    }
    return true;
}

// F68-100d: a -dev package's libfoo.so → libfoo.so.1 points into another payload.
void repairLinks(const std::vector<fs::path>& payloads) {
    std::map<std::string, fs::path> index;
    std::error_code ec;
    for (const fs::path& pl : payloads) {
        for (auto it = fs::recursive_directory_iterator(pl, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            if (fs::is_regular_file(it->path(), e2)) {        // a file, or a working link to one
                index.emplace(it->path().filename().string(), it->path());
            }
        }
    }
    for (const fs::path& pl : payloads) {
        for (auto it = fs::recursive_directory_iterator(pl, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            const fs::path link = it->path();
            if (!fs::is_symlink(fs::symlink_status(link, e2)) || fs::exists(link, e2)) { continue; }
            fs::path target = fs::read_symlink(link, e2);
            auto hit = index.find(target.filename().string());
            fs::remove(link, e2);
            if (hit != index.end()) {
                fs::create_symlink(hit->second, link, e2);
            } else {
                say("  removed the broken link " + link.string() + " → " + target.string() +
                    ": its runtime package is not in the configuration (spec/68 F68-100d)");
            }
        }
    }
}

// ── §7.3: git packages ────────────────────────────────────────────────────

std::string trim(std::string s) {
    while (!s.empty() && aiml::ascii_isspace(static_cast<unsigned char>(s.back())) != 0) { s.pop_back(); }
    size_t i = 0;
    while (i < s.size() && aiml::ascii_isspace(static_cast<unsigned char>(s[i])) != 0) { ++i; }
    return s.substr(i);
}

std::string gitHead(const fs::path& dir) {
    std::string out;
    std::string ret_val = "";
    if (!(spawnWait({"git", "-C", dir.string(), "rev-parse", "HEAD"}, {}, "", true, &out) != 0)) {
        ret_val = trim(out);
    }
    return ret_val;
}

bool ensureGit(const GitPkg& g, const fs::path& cache) {
    if (which("git").empty()) { refuse("git_packages need git, and there is no git on PATH (spec/68 F68-105)"); }
    std::error_code ec;
    fs::path base = cache / "git" / g.name;
    fs::path dir = g.digest.empty() ? fs::path() : base / g.digest;
    auto failOrSkip = [&](const std::string& why) -> bool {
        if (!g.required) {
            say("  git " + g.name + " (optional): " + why + " — skipped");
            return false;
        }
        refuse("the git package " + g.name + ": " + why);
    };
    if (dir.empty() || !fs::is_directory(dir, ec)) {
        fs::create_directories(base, ec);
        fs::path tmp = base / ("_clone." + std::to_string(getpid()));
        fs::remove_all(tmp, ec);
        std::vector<std::string> cmd = {"git", "clone", "--depth", "1"};
        if (!g.ref.empty() && g.ref != "HEAD") { cmd.push_back("--branch"); cmd.push_back(g.ref); }
        cmd.push_back(g.repo);
        cmd.push_back(tmp.string());
        say(show(cmd));
        if (spawnWait(cmd, {}, "", false) != 0) {
            fs::remove_all(tmp, ec);
            return failOrSkip("git clone " + g.repo + " (ref " + g.ref + ") failed");
        }
        std::string head = gitHead(tmp);
        if (!g.digest.empty() && head != g.digest) {
            std::vector<std::string> fetch = {"git", "-C", tmp.string(), "fetch", "--depth", "1", "origin", g.digest};
            say(show(fetch));
            bool ok = spawnWait(fetch, {}, "", false) == 0;
            if (ok) { ok = spawnWait({"git", "-C", tmp.string(), "checkout", "-q", "--detach", g.digest}, {}, "", false) == 0; }
            head = gitHead(tmp);
            if (!ok || head != g.digest) {
                fs::remove_all(tmp, ec);
                return failOrSkip("the pinned commit " + g.digest + " is not to be had from " + g.repo +
                                  " (ref " + g.ref + " is at " + (head.empty() ? "?" : head) + ")");
            }
        }
        if (head.empty()) { fs::remove_all(tmp, ec); return failOrSkip("the clone has no HEAD"); }
        if (g.digest.empty()) {
            say("  git " + g.name + " has no digest — pin \"digest\": \"" + head + "\" (spec/68 F68-105)");
        }
        dir = base / head;
        if (fs::is_directory(dir, ec)) { fs::remove_all(tmp, ec); }
        else { fs::rename(tmp, dir, ec); }
        if (ec) { refuse("cannot move the clone to " + dir.string() + ": " + ec.message()); }
    }
    // F68-106: the setup commands, until they have all succeeded once.
    fs::path marker = dir / ".aiml_setup_done";
    if (!g.setup.empty() && !fs::exists(marker, ec)) {
        for (const auto& cmd : g.setup) {
            if (cmd.empty()) { continue; }
            say(show(cmd));
            const int32_t rc = spawnWait(cmd, {}, dir.string(), false);
            if (rc != 0) {
                return failOrSkip("the setup command '" + cmd[0] + "' failed (exit " + std::to_string(rc) + ")");
            }
        }
        std::ofstream(marker) << "done\n";
    }
    // F68-107: current → the commit directory.
    fs::path current = base / "current";
    fs::remove(current, ec);
    fs::create_directory_symlink(dir.filename(), current, ec);
    return true;
}

void fetchPackages(const Config& c) {
    if (!(c.apt.empty() && c.git.empty())) {
        fs::path cache = cacheRoot();
        std::vector<fs::path> payloads;
        for (const AptPkg& p : c.apt) {
            if (ensureApt(p, cache)) { payloads.push_back(cache / "apt" / p.name / p.arch / p.version / "payload"); }
        }
        if (!payloads.empty()) { repairLinks(payloads); }
        for (const GitPkg& g : c.git) { static_cast<void>(ensureGit(g, cache)); }
    }
}

// F68-102: a ':' in a library path splits the RUNPATH; inside the cache it gets a
// colon-free alias.  "" → leave the entry out.
std::string rpathEntry(const std::string& dir) {
    // Absolute, always: `aiml venv` bundles a venv's third-party libraries by
    // resolving the binary's RUNPATH with ldd (spec/68), and a tool run from any
    // other directory cannot resolve a relative `__exodus_cache/...` entry -- the
    // library is then silently left out of the venv (F68-102a).
    std::error_code eca;
    fs::path absDir = fs::absolute(fs::path(dir), eca).lexically_normal();
    std::string abs = eca ? fs::path(dir).lexically_normal().string() : absDir.string();
    if (abs.find(':') == std::string::npos) { return abs; }
    fs::path cache = fs::absolute(cacheRoot(), eca).lexically_normal();
    fs::path real = absDir;
    fs::path rel = real.lexically_relative(cache);
    if (rel.empty() || *rel.begin() == ".." || cache.string().find(':') != std::string::npos) {
        say("  " + dir + " contains ':' and lies outside the cache — not added to the rpath (spec/68 F68-102)");
        return "";
    }
    fs::path alias = cache / "rpath";
    for (const auto& part : rel) {
        std::string s = part.string();
        std::string esc;
        for (char ch : s) { esc += ch == ':' ? std::string("%3a") : std::string(1, ch); }
        alias /= esc;
    }
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(alias, ec))) {
        if (fs::read_symlink(alias, ec) == real) { return alias.string(); }
        fs::remove(alias, ec);
    } else if (fs::exists(alias, ec)) {
        say("  " + alias.string() + " exists and is no link — " + dir + " not added to the rpath");
        return "";
    } else {
        // No other case.
    }
    fs::create_directories(alias.parent_path(), ec);
    fs::create_directory_symlink(real, alias, ec);
    if (ec) {
        say("  cannot make the rpath alias " + alias.string() + ": " + ec.message());
        return "";
    }
    return alias.string();
}

// The first x.y.z in a text, "" when there is none.
std::string firstVersion(const std::string& text) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (aiml::ascii_isdigit(static_cast<unsigned char>(text[i])) == 0) { continue; }
        if (i > 0 && (aiml::ascii_isalnum(static_cast<unsigned char>(text[i - 1])) != 0 || text[i - 1] == '.')) { continue; }
        size_t j = i;
        int32_t dots = 0;
        while (j < text.size() && (aiml::ascii_isdigit(static_cast<unsigned char>(text[j])) != 0 || text[j] == '.')) {
            if (text[j] == '.') { ++dots; }
            ++j;
        }
        std::string cand = text.substr(i, j - i);
        while (!cand.empty() && cand.back() == '.') { cand.pop_back(); --dots; }
        if (dots == 2) { return cand; }
        i = j;
    }
    return "";
}

// F68-89: the wasm32 runtime and the emcc that links against it come from the same
// emsdk.  A library path that holds libaiml_wasm.a and its emsdk.version (F68-90)
// names the version; an emcc of another version is refused before anything is built.
void checkEmsdk(const Config& c, const std::string& file) {
    for (const std::string& p : c.libraryPaths) {
        std::error_code ec;
        fs::path stamp = fs::path(p) / "emsdk.version";
        if (!fs::is_regular_file(fs::path(p) / "libaiml_wasm.a", ec) || !fs::is_regular_file(stamp, ec)) {
            continue;
        }
        std::ifstream in(stamp);
        std::string want;
        std::getline(in, want);
        want = firstVersion(want);
        if (want.empty()) { continue; }
        std::string out;
        const int32_t rc = spawnWait({c.linker, "--version"}, c.env, "", false, &out);
        if (rc == 127) { refuse(file + ": the linker '" + c.linker + "' could not be run (not on PATH? "
                              "activate emsdk " + want + ", or set $EMCC)"); }
        std::string have = firstVersion(out);
        if (have != want) {
            refuse(file + ": " + p + "/libaiml_wasm.a was built with emsdk " + want + ", but '" +
                   c.linker + "' is " + (have.empty() ? std::string("of no version it names") : have) +
                   " — activate emsdk " + want + " (spec/68 F68-89)");
        }
        return;
    }
}

// F68-117/F68-118: every pin is checked before anything is compiled; a mismatch is one
// line on stderr in a fixed form and does not stop the build.
void checkPins(const Config& c) {
    if (!c.pins.empty()) {
        std::map<std::string, std::string> installed;   // tool → version, from the active venv
        std::string root = venvRoot();
        bool haveRecord = false;
        if (!root.empty()) {
            fs::path rec = fs::path(root) / "lib" / "aiml" / "aiml.installed.json";
            std::error_code ec;
            if (fs::is_regular_file(rec, ec)) {
                try {
                    YAML::Node tools = YAML::LoadFile(rec.string())["tools"];
                    if (tools && tools.IsMap()) {
                        for (const auto& kv : tools) { installed[kv.first.as<std::string>()] = scalar(kv.second["version"]); }
                    }
                } catch (const std::exception&) {}
            }
            haveRecord = true;
        }
        for (const Pin& pin : c.pins) {
            std::string found;
            std::string reason;
            if (pin.kind == "compiler") {
                // The aiml compiler: c.compiler, unless C/C++ sources made that the C compiler.
                bool hasC = false;
                for (const std::string& s : c.sources) { hasC = hasC || isCSource(fs::path(s).extension().string()); }
                std::string comp = hasC ? compilerFromEnv() : c.compiler;
                if (!comp.empty() && comp.find('/') == std::string::npos) { comp = which(comp); }
                std::error_code ec;
                fs::path real = comp.empty() ? fs::path() : fs::weakly_canonical(fs::path(comp), ec);
                fs::path stamp = real.parent_path().parent_path() / "lib" / "aiml.version";
                found = comp.empty() ? "" : firstLine(stamp);
                if (found.empty()) { reason = "no " + stamp.string() + " — not a released compiler"; }
            } else {
                auto it = installed.find(pin.name);
                if (!haveRecord) { reason = "no venv to look in"; }
                else if (it == installed.end()) { reason = "not installed in " + root; }
                else { found = it->second; }
                if (reason.empty() && found.empty()) { reason = "installed without a version"; }
            }
            std::vector<unsigned long> v;
            if (reason.empty()) {
                if (!parseVersion(found, v)) { reason = "not a released version"; }
            }
            if (reason.empty() && admits(pin, v)) { continue; }
            std::cerr << "aiml: version-mismatch " << pin.kind << " " << pin.name << " "
                      << (found.empty() ? "none" : found) << " not in " << showPin(pin) << " ("
                      << c.file << ")" << (reason.empty() ? "" : " — " + reason) << std::endl;
        }
    }
}

// ── §7.4: C and C++ ───────────────────────────────────────────────────────

fs::file_time_type mtime(const fs::path& p, bool& exists) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    exists = !ec;
    return t;
}

// The files a .d (Makefile format) names after its first ':'.
std::vector<std::string> depfile(const fs::path& d) {
    std::ifstream in(d);
    if (!in) { return {}; }
    std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string flat;
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i] == '\\' && i + 1 < all.size() && all[i + 1] == '\n') { flat += ' '; ++i; continue; }
        flat += all[i];
    }
    // only the first rule: `-MP` adds empty phony rules after it
    const size_t nl = flat.find('\n');
    std::string rule = nl == std::string::npos ? flat : flat.substr(0, nl);
    size_t colon = rule.find(": ");
    if (colon == std::string::npos) { colon = rule.find(':'); }
    if (colon == std::string::npos) { return {}; }
    std::vector<std::string> out;
    std::stringstream ss(rule.substr(colon + 1));
    std::string w;
    while (ss >> w) { out.push_back(w); }
    return out;
}

// F68-112: compile again or not.
bool upToDate(const fs::path& src, const fs::path& obj, const Config& c) {
    bool have = false;
    bool e = false;
    auto objT = mtime(obj, have);
    if (!have) { return false; }
    if (mtime(src, e) > objT || !e) { return false; }
    if (mtime(c.file, e) > objT && e) { return false; }
    if (c.compiler.find('/') != std::string::npos) {
        if (mtime(c.compiler, e) > objT && e) { return false; }
    }
    fs::path d = obj;
    d.replace_extension(".d");
    std::error_code ec;
    if (!fs::is_regular_file(d, ec)) { return false; }
    for (const std::string& dep : depfile(d)) {
        auto t = mtime(dep, e);
        if (!e || t > objT) { return false; }
    }
    return true;
}

std::vector<std::string> cCompileLine(const Config& c, const std::string& src, const fs::path& obj) {
    std::vector<std::string> cmd = {c.compiler};
    cmd.insert(cmd.end(), c.compilerFlags.begin(), c.compilerFlags.end());
    cmd.insert(cmd.end(), {"-c", fs::absolute(src).lexically_normal().string(), "-o", obj.string(), "-MMD", "-MP"});
    std::string ext = fs::path(src).extension().string();
    if (!c.langStd.empty()) { cmd.push_back((ext == ".c" ? "-std=c" : "-std=c++") + c.langStd); }
    cmd.push_back("-O" + c.optimization);
    if (c.debug) { cmd.push_back("-g"); }
    for (const std::string& w : c.warnings) { cmd.push_back("-W" + w); }
    if (c.werror) { cmd.push_back("-Werror"); }
    cmd.insert(cmd.end(), c.includes.begin(), c.includes.end());
    cmd.insert(cmd.end(), c.defines.begin(), c.defines.end());
    return cmd;
}

struct CompileJob {
    std::string src;
    fs::path obj;
    std::vector<std::string> cmd;
};

constexpr int32_t kDefaultJobs = 4;   // as exodus: without `-j` and `jobs` (F68-112)

// Runs the compiles, `jobs` at a time, each in a process of its own.  As in exodus a failure
// stops none of the others; afterwards every failed source is named and the build ends.
void runCompiles(const std::vector<CompileJob>& todo, int32_t jobs, const std::vector<std::string>& env,
                 const std::string& file) {
    std::atomic<size_t> next{0};
    std::vector<int32_t> results(todo.size(), 0);   // each worker writes only its own entries
    auto worker = [&]() {
        for (size_t i = next++; i < todo.size(); i = next++) {
            say(show(todo[i].cmd));
            results[i] = spawnWait(todo[i].cmd, env, "", false);
            if (results[i] != 0) {
                std::error_code ec;
                fs::remove(todo[i].obj, ec);   // a half-written object is not up to date
            }
        }
    };
    std::vector<std::thread> pool;
    const int32_t workers = std::min<int32_t>(jobs, static_cast<int32_t>(todo.size()));
    for (int32_t i = 0; i < workers; ++i) { pool.emplace_back(worker); }
    for (auto& th : pool) { th.join(); }
    std::string failures;
    for (size_t i = 0; i < todo.size(); ++i) {
        if (results[i] == 0) { continue; }
        if (!failures.empty()) { failures += "\naiml build: "; }
        failures += file + ": compiling " + todo[i].src;
        if (results[i] == 127) { failures += ": '" + todo[i].cmd[0] + "' could not be run (not on PATH?)"; }
        else { failures += " failed (exit " + std::to_string(results[i]) + ")"; }
    }
    if (!failures.empty()) { refuse(failures); }
}

// Compile what is not up to date; the objects of all sources, in their order.
std::vector<std::string> compileC(const Config& c, const std::vector<std::string>& srcs,
                                  const fs::path& dir, int32_t jobs, const std::string& file) {
    std::vector<std::string> objects;
    std::vector<CompileJob> todo;
    std::error_code ec;
    for (const std::string& src : srcs) {
        fs::path obj = objectBase(dir, src).replace_extension(".o");
        objects.push_back(obj.string());
        fs::create_directories(obj.parent_path(), ec);
        if (upToDate(src, obj, c)) { say("  " + src + " is up to date"); }
        else { todo.push_back({src, obj, cCompileLine(c, src, obj)}); }
    }
    runCompiles(todo, jobs, c.env, file);
    return objects;
}

// ── F68-197: .aiml sources that need no compile ───────────────────────────

// What a file is, without reading it: "<size> <mtime> <path>", or "missing <path>".
std::string fileState(const std::string& path) {
    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) { return "missing " + path; }
    const auto when = fs::last_write_time(path, ec).time_since_epoch();
    if (ec) { return "missing " + path; }
    return std::to_string(size) + " " +
           std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(when).count()) + " " + path;
}

// One .aiml source and what its last compile left: the record next to the object holds all
// that went into it.  It is compared as a whole, so a difference in any part — an option, the
// compiler, a file older than before — means compiling again.
struct AimlUnit {
    CompileJob job;
    std::string context;                 // command, compiler, environment, assets
    std::vector<std::string> objects;    // its own and those of its imports
    std::vector<std::string> inputs;     // every file it was made from

    std::string recordPath() const { return job.obj.string() + ".built"; }
    std::string depPath() const { return fs::path(job.obj).replace_extension(".d").string(); }

    std::string record() const {
        std::string text = "aiml build record 1\n" + context;
        for (const std::string& o : objects) { text += "object " + o + "\n"; }
        for (const std::string& i : inputs) { text += "input " + fileState(i) + "\n"; }
        return text;
    }

    // The files the record on disk names; "" and nothing when there is none.
    std::string readRecord() {
        std::ifstream in(recordPath(), std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        objects.clear();
        inputs.clear();
        std::stringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.rfind("object ", 0) == 0) { objects.push_back(line.substr(7)); }
            else if (line.rfind("input ", 0) == 0) {
                // "input <size> <mtime> <path>" or "input missing <path>"
                size_t at = line.find(' ', 6);
                if (at != std::string::npos && line.compare(6, 8, "missing ") != 0) { at = line.find(' ', at + 1); }
                if (at != std::string::npos) { inputs.push_back(line.substr(at + 1)); }
            } else {
                // The context.
            }
        }
        return text;
    }

    bool upToDate() {
        const std::string text = readRecord();
        bool ret_val = !text.empty() && text == record();
        for (const std::string& o : objects) {
            std::error_code ec;
            const uintmax_t size = fs::file_size(o, ec);
            ret_val = ret_val && !ec && size > 0;
        }
        return ret_val;
    }

    std::set<std::string> files() const {
        std::set<std::string> all(objects.begin(), objects.end());
        all.insert({recordPath(), depPath()});
        return all;
    }
};

// Files an `@package` import is looked up in (spec/21 §3.1), whether they exist or not: a
// table that appears changes what an import means.
void addPackageTables(const std::string& importer, std::set<std::string>& tables) {
    fs::path cur = fs::absolute(importer).parent_path();
    while (true) {
        tables.insert((cur / "aiml.packages.json").string());
        if (cur == cur.parent_path()) { break; }
        cur = cur.parent_path();
    }
}

// After a compile that began at `began`: reads its `.d` file and writes the record.  No record
// — and so a compile next time — when the result cannot be described: an import without its
// object, or an input written since.
void writeRecord(AimlUnit& u, const std::string& compiler, const std::string& packagesEnv,
                 fs::file_time_type began) {
    std::ifstream in(u.depPath(), std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.empty()) { return; }
    if (text.back() == '\n') { text.pop_back(); }
    std::error_code ec;
    std::set<std::string> tables;
    const std::string source = fs::absolute(u.job.src).string();
    u.objects = {u.job.obj.string()};
    u.inputs = {source};
    addPackageTables(source, tables);
    tables.insert((fs::current_path() / "aiml.packages.json").string());
    if (!packagesEnv.empty()) { tables.insert(fs::absolute(packagesEnv).string()); }
    const fs::path exe = fs::canonical(compiler, ec);
    if (!ec) {
        tables.insert((exe.parent_path().parent_path() / "lib" / "aiml" / "aiml.packages.json").string());
    }
    // The compiler writes one file per line ("<object>: <source> \\\n  <file> \\\n  …"), so a
    // path may hold spaces.  The first entry is the source.
    const std::string sep = " \\\n  ";
    for (size_t at = text.find(sep); at != std::string::npos;) {
        const size_t from = at + sep.size();
        at = text.find(sep, from);
        const std::string dep = text.substr(from, at == std::string::npos ? at : at - from);
        u.inputs.push_back(dep);
        std::string name;                // as resolveImport() names the object of an import
        for (const char ch : dep) { name += aiml::ascii_isalnum(static_cast<unsigned char>(ch)) != 0 ? ch : '_'; }
        const fs::path side = u.job.obj.parent_path() / (name + u.job.obj.extension().string());
        const bool there = fs::is_regular_file(side, ec);
        if (there) { u.objects.push_back(side.string()); }
        if (fs::path(dep).extension() == ".aiml") {
            if (!there) { return; }
            addPackageTables(dep, tables);
        }
    }
    u.inputs.insert(u.inputs.end(), tables.begin(), tables.end());
    for (const std::string& i : u.inputs) {
        const auto t = fs::last_write_time(i, ec);
        if (!ec && t >= began) { return; }
    }
    std::ofstream(u.recordPath(), std::ios::binary | std::ios::trunc) << u.record();
}

// The configuration and the hooks of these stages: as in exodus, a newer one builds again —
// a hook may have written anything.
std::string buildFiles(const Config& c, const std::vector<std::string>& stages) {
    std::string text = "config " + fileState(c.file) + "\n";
    for (const std::string& stage : stages) {
        const auto it = c.hooks.find(stage);
        if (it != c.hooks.end()) { text += "hook " + fileState(it->second) + "\n"; }
    }
    return text;
}

// Every file below the given roots, in a fixed order.
std::string treeState(const std::vector<std::string>& roots) {
    std::set<std::string> found;
    std::error_code ec;
    for (const std::string& root : roots) {
        if (fs::is_directory(root, ec)) {
            for (const auto& ent : fs::recursive_directory_iterator(root, ec)) {
                if (ent.is_regular_file(ec)) { found.insert(fileState(ent.path().string())); }
            }
        } else {
            found.insert(fileState(root));
        }
    }
    std::string text;
    for (const std::string& f : found) { text += "asset " + f + "\n"; }
    return text;
}

// All that reaches the compile besides the files its `.d` names.
std::string compileContext(const Config& c, const std::vector<std::string>& cmd,
                           const std::vector<std::string>& assetRoots) {
    std::string text = buildFiles(c, {"pre_compilation"});
    for (const std::string& a : cmd) { text += "arg " + a + "\n"; }
    std::error_code ec;
    const fs::path exe = fs::canonical(which(cmd[0]), ec);
    text += "compiler " + fileState(ec ? cmd[0] : exe.string()) + "\n";
    // The switches of the compiler are variables too (AIML_MEM_V3, AIML_TRACE, …).
    std::map<std::string, std::string> vars;
    auto add = [&vars](const std::string& kv) {
        const size_t eq = kv.find('=');
        const std::string name = kv.substr(0, eq);
        if (eq == std::string::npos || name.rfind("AIML_", 0) != 0) { return; }
        if (name != "AIML_JOBS" && name != "AIML_CACHE") { vars[name] = kv.substr(eq + 1); }
    };
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) { add(*e); }
    for (const std::string& kv : c.env) { add(kv); }
    for (const auto& kv : vars) { text += "env " + kv.first + "=" + kv.second + "\n"; }
    // Every asset, not only those a `.d` names: a new one can be the one a name now means.
    return text + treeState(assetRoots);
}

// ── F68-198: an artifact that needs no link ───────────────────────────────

// The files a link writes: the artifact, and for wasm what emcc puts beside the .html.
std::vector<std::string> linkOutputs(const fs::path& output, bool wasm) {
    std::vector<std::string> files = {output.string()};
    if (wasm) {
        for (const char* const ext : {".js", ".wasm", ".data"}) {
            files.push_back(fs::path(output).replace_extension(ext).string());
        }
    }
    return files;
}

// All that goes into a link.
std::string linkContext(const Config& c, const std::vector<std::string>& cmd,
                        const std::vector<std::string>& objects, const std::vector<std::string>& assetRoots,
                        bool strip) {
    std::string text = "aiml link record 1\n" + buildFiles(c, {"pre_compilation", "pre_linkage"});
    for (const std::string& a : cmd) { text += "arg " + a + "\n"; }
    for (const std::string& e : c.env) { text += "env " + e + "\n"; }
    std::error_code ec;
    const fs::path exe = fs::canonical(which(cmd[0]), ec);
    text += "linker " + fileState(ec ? cmd[0] : exe.string()) + "\n";
    text += strip ? "strip\n" : "";
    if (!c.script.empty()) { text += "script " + fileState(c.script) + "\n"; }
    for (const std::string& o : objects) { text += "object " + fileState(o) + "\n"; }
    for (const std::string& l : c.libraries) {
        for (const std::string& p : c.libraryPaths) {
            for (const char* const ext : {".so", ".a"}) {
                text += "library " + fileState((fs::path(p) / ("lib" + l + ext)).string()) + "\n";
            }
        }
    }
    return text + treeState(assetRoots);
}

std::string outputsState(const std::vector<std::string>& outputs) {
    std::string text;
    for (const std::string& f : outputs) { text += "output " + fileState(f) + "\n"; }
    return text;
}

std::string readAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Empties a directory but for `keep`.
void clearExcept(const fs::path& dir, const std::set<std::string>& keep) {
    std::error_code ec;
    std::vector<fs::path> all;
    for (const auto& ent : fs::recursive_directory_iterator(dir, ec)) { all.push_back(ent.path()); }
    // Contents before their directory; one that still holds something stays.
    std::sort(all.rbegin(), all.rend());
    for (const fs::path& p : all) {
        if (keep.count(p.string()) == 0) { fs::remove(p, ec); }
    }
}

// spec/77: locate the bundled schema→model generator. $AIML_SCHEMAGEN wins; otherwise
// candidates relative to the running compiler (/proc/self/exe): the installed layout
// (<bin>/../lib/hooks), the release tarball / venv (<bin>/../lib/aiml-builtin/hooks) and the
// build tree (out/<name>/aiml → repo/lib/hooks).
std::string schemagenPath() {
    if (const char* const e = std::getenv("AIML_SCHEMAGEN"); e != nullptr && *e != '\0') {
        std::error_code ec;
        if (fs::is_regular_file(e, ec)) { return e; }
    }
    std::error_code ec;
    const fs::path exe = fs::canonical("/proc/self/exe", ec);
    if (!ec) {
        const fs::path d = exe.parent_path();
        const std::array<fs::path, 4> cands = {
            d / ".." / "lib" / "hooks" / "schemagen.aiml",         // installed: bin/aiml → ../lib
            // release tarball and venv: lib/<name>/ ships as lib/aiml-builtin/<name>/ (F68-139)
            d / ".." / "lib" / "aiml-builtin" / "hooks" / "schemagen.aiml",
            d / ".." / ".." / "lib" / "hooks" / "schemagen.aiml",  // tree: out/aiml/aiml → repo/lib
            d / "lib" / "hooks" / "schemagen.aiml",
        };
        for (const fs::path& p : cands) {
            std::error_code pe;
            if (fs::is_regular_file(p, pe)) { return fs::weakly_canonical(p, pe).string(); }
        }
    }
    return "";
}

// spec/77: run the generator as a pre_compilation step. aimlc is the compiler that runs the
// hook (a hook is aiml, whatever compiles C). Non-zero exit aborts the build (via run()).
void runSchemaGen(const Config& c, const fs::path& dir, const fs::path& output,
                  const std::string& file, const std::string& aimlc) {
    const std::string gen = schemagenPath();
    if (gen.empty()) {
        refuse(file + ": schemed_model is set but the generator lib/hooks/schemagen.aiml was not "
               "found — set $AIML_SCHEMAGEN or install it next to the compiler (spec/77)");
    }
    std::vector<std::string> env = c.env;
    env.push_back("AIML_BUILD_STAGE=pre_compilation");
    env.push_back("AIML_BUILD_CONFIG=" + c.file);
    env.push_back("AIML_BUILD_NAME=" + c.name);
    env.push_back("AIML_BUILD_DIR=" + dir.string());
    env.push_back("AIML_BUILD_OUTPUT=" + output.string());
    if (!c.schemedOutDir.empty()) { env.push_back("AIML_SCHEMED_OUT_DIR=" + c.schemedOutDir); }
    run({aimlc, gen}, env, file + ": the schema→model generator (schemed_model)");
}

void buildOne(const std::string& file, int32_t jobsArg, bool strip, bool clean, const std::string& optimizeArg) {
    say("building " + file);
    Config c = load(file, true);
    checkPins(c);                                               // §7.5: warn at once, build on
    fetchPackages(c);                                           // §7.2, §7.3: before anything
    std::error_code ec;
    fs::path cwd = fs::current_path();
    fs::path dir = cwd / "out" / safeName(c.name);           // F68-83

    std::vector<std::string> cSrcs;
    std::vector<std::string> aimlSrcs;
    std::vector<std::string> givenObjs;
    for (const std::string& src : c.sources) {
        std::string ext = fs::path(src).extension().string();
        if (ext == ".o") { givenObjs.push_back(fs::absolute(src).string()); }
        else if (isCSource(ext)) { cSrcs.push_back(src); }
        else { aimlSrcs.push_back(src); }
    }
    // F68-83/112: a pure aiml build empties its directory; with C/C++ sources the
    // directory stays (incremental), and the aiml objects get one of their own.
    // F68-197: what the last build recorded of the sources stays until the hooks have run.
    const bool wasm = c.outputType == "wasm";
    fs::path aimlDir = cSrcs.empty() ? dir : dir / "aiml";
    if (clean) { fs::remove_all(dir, ec); }
    std::vector<AimlUnit> units;
    std::set<std::string> recorded;
    for (const std::string& src : aimlSrcs) {
        AimlUnit u;
        u.job.src = src;
        u.job.obj = objectBase(aimlDir, src).replace_extension(wasm ? ".ll" : ".o");
        if (!u.readRecord().empty()) {
            const std::set<std::string> files = u.files();
            recorded.insert(files.begin(), files.end());
        }
        units.push_back(std::move(u));
    }

    std::string outName = c.name;                              // F68-84
    std::string bare = c.name.rfind("lib", 0) == 0 ? c.name.substr(3) : c.name;
    if (c.outputType == "shared_lib") { outName = "lib" + bare + ".so"; }
    if (c.outputType == "static_lib") { outName = "lib" + bare + ".a"; }   // F68-113
    if (wasm) { outName = c.name + ".html"; }                      // F68-88: emcc writes .html, .js, .wasm
    if (wasm) { checkEmsdk(c, file); }
    fs::path output = (c.inCwd ? cwd : dir) / outName;
    // F68-198: the artifact of the last build stays until it is known to be out of date.
    const std::vector<std::string> outputs = linkOutputs(output, wasm);
    const std::string linkRecord = (dir / (outName + ".linked")).string();
    if (fs::is_regular_file(linkRecord, ec)) {
        recorded.insert(linkRecord);
        recorded.insert(outputs.begin(), outputs.end());
        if (!c.mapFile.empty()) { recorded.insert(fs::absolute(c.mapFile).lexically_normal().string()); }
    }
    clearExcept(aimlDir, recorded);
    fs::create_directories(dir, ec);
    if (ec) { refuse("cannot make " + dir.string() + ": " + ec.message()); }

    auto hook = [&](const char* stage) {
        auto it = c.hooks.find(stage);
        if (it == c.hooks.end()) { return; }
        std::vector<std::string> env = c.env;
        env.push_back(std::string("AIML_BUILD_STAGE=") + stage);
        env.push_back("AIML_BUILD_CONFIG=" + c.file);
        env.push_back("AIML_BUILD_NAME=" + c.name);
        env.push_back("AIML_BUILD_DIR=" + dir.string());
        env.push_back("AIML_BUILD_OUTPUT=" + output.string());
        std::string aimlc = c.compiler;
        if (!cSrcs.empty()) { aimlc = compilerFromEnv(); }         // a hook is aiml, whatever compiles C
        run({aimlc, it->second}, env, file + ": the " + std::string(stage) + " hook " + it->second);
    };

    // spec/77: the bundled schema→model generator runs first, before any user pre_compilation
    // hook, so the hook (and the compile below) see the generated model .aiml.
    if (c.schemedModel) {
        std::string genc = c.compiler;
        if (!cSrcs.empty()) { genc = compilerFromEnv(); }
        runSchemaGen(c, dir, output, file, genc);
    }
    hook("pre_compilation");
    std::vector<std::string> objects = givenObjs;
    const int32_t jobs = jobsArg > 0 ? jobsArg : (c.jobs > 0 ? c.jobs : kDefaultJobs);
    if (!cSrcs.empty()) {
        std::vector<std::string> cObjs = compileC(c, cSrcs, dir, jobs, file);
        objects.insert(objects.end(), cObjs.begin(), cObjs.end());
    }
    if (!aimlSrcs.empty()) {
        std::string aimlc = cSrcs.empty() ? c.compiler : compilerFromEnv();
        if (aimlc.empty()) { refuse(file + ": .aiml sources need $AIML (spec/68 F68-21)"); }
        fs::create_directories(aimlDir, ec);
        std::vector<std::string> assetRoots = c.assets;
        const std::string venvAssets = compilerVenvAssets(which(aimlc));
        if (!venvAssets.empty()) { assetRoots.push_back(venvAssets); }
        std::vector<AimlUnit*> old;
        std::set<std::string> valid;
        for (AimlUnit& u : units) {
            fs::create_directories(u.job.obj.parent_path(), ec);
            std::vector<std::string> cmd = {aimlc, fs::absolute(u.job.src).string(), "-o", u.job.obj.string()};
            if (wasm) {                                        // F68-88, as tools/run_wasm_test.sh
                cmd.push_back("--target");
                cmd.push_back("wasm32");
                cmd.push_back("--emit-main");
            }
            if (!c.assets.empty()) {
                std::string roots = "--asset-roots=";
                for (size_t i = 0; i < c.assets.size(); ++i) { roots += (i != 0 ? "," : "") + c.assets[i]; }
                cmd.push_back(roots);
            }
            cmd.insert(cmd.end(), c.includes.begin(), c.includes.end());
            cmd.insert(cmd.end(), c.aimlDefines.begin(), c.aimlDefines.end());   // spec/72 F72-1
            if (!optimizeArg.empty()) { cmd.push_back(optimizeArg); }                // spec/70 F70-104
            u.job.cmd = cmd;
            u.context = compileContext(c, cmd, assetRoots);
            if (u.upToDate()) {
                say("  " + u.job.src + " is up to date");
                const std::set<std::string> files = u.files();
                valid.insert(files.begin(), files.end());
            } else {
                old.push_back(&u);
            }
        }
        // Nothing of a compile that is out of date stays — above all not the object of an
        // import the source no longer has.  Its record goes before the compile starts, so an
        // interrupted build is not taken for a finished one.
        std::vector<CompileJob> todo;
        for (const AimlUnit* const u : old) {
            for (const std::string& f : u->files()) {
                if (valid.count(f) == 0) { fs::remove(f, ec); }
            }
            todo.push_back(u->job);
        }
        if (!todo.empty()) {
            // A build that fails from here on leaves no old artifact in its directory.
            if (!c.inCwd) { for (const std::string& f : outputs) { fs::remove(f, ec); } }
            // F68-196: the sources compile at once; what is left of the jobs goes to their
            // imports.  Together never more than `jobs`.
            const int32_t atOnce = std::min<int32_t>(jobs, static_cast<int32_t>(todo.size()));
            std::vector<std::string> env = c.env;
            env.push_back("AIML_JOBS=" + std::to_string(jobs / atOnce));
            const auto began = fs::file_time_type::clock::now();
            const char* const packages = std::getenv("AIML_PACKAGES");
            std::string packagesEnv = packages != nullptr ? packages : "";
            for (const std::string& kv : c.env) {
                if (kv.rfind("AIML_PACKAGES=", 0) == 0) { packagesEnv = kv.substr(kv.find('=') + 1); }
            }
            // A failed compile leaves no object; the others need not be repeated for it.
            auto writeRecords = [&]() {
                for (AimlUnit* const u : old) {
                    if (fs::is_regular_file(u->job.obj, ec)) { writeRecord(*u, which(aimlc), packagesEnv, began); }
                }
            };
            try {
                runCompiles(todo, atOnce, env, file);
            } catch (const Failure&) {
                writeRecords();
                throw;
            }
            writeRecords();
        }
        // F68-83/197: only what belongs to this build is in the directory, so every object is ours.
        // For wasm the compiler writes LLVM IR (.ll) — the module and its imports.
        const std::string objExt = wasm ? ".ll" : ".o";
        std::vector<std::string> built;
        for (const auto& ent : fs::recursive_directory_iterator(aimlDir, ec)) {
            if (ent.is_regular_file() && ent.path().extension() == objExt) { built.push_back(ent.path().string()); }
        }
        std::sort(built.begin(), built.end());
        objects.insert(objects.end(), built.begin(), built.end());
    }

    hook("pre_linkage");
    std::vector<std::string> cmd;
    std::vector<std::string> bundled;                          // assets inside a wasm bundle
    if (c.outputType == "static_lib") {                        // F68-113
        cmd = {c.linker, "rcs", output.string()};
        cmd.insert(cmd.end(), objects.begin(), objects.end());
    } else {
        cmd = {c.linker};
        cmd.insert(cmd.end(), objects.begin(), objects.end());
        cmd.push_back("-o");
        cmd.push_back(output.string());
        if (c.outputType == "shared_lib") { cmd.push_back("-shared"); }
        if (wasm) {                                            // F68-88: assets go into the bundle
            bundled = c.assets;
            for (const std::string& a : c.assets) { cmd.push_back("--preload-file=" + a); }
            // F68-128: the project's package in the compiler's venv, under the absolute path the
            // module registers its files by.
            std::string venvAssets = compilerVenvAssets(compilerFromEnv());
            if (!venvAssets.empty()) {
                bundled.push_back(venvAssets);
                cmd.push_back("--preload-file=" + venvAssets + "@" + venvAssets);
            }
        }
        cmd.insert(cmd.end(), c.linkerFlags.begin(), c.linkerFlags.end());
        if (!c.script.empty()) { cmd.push_back("-T" + c.script); }
        if (!c.mapFile.empty()) { cmd.push_back("-Wl,-Map=" + c.mapFile); }
        for (const std::string& p : c.libraryPaths) {
            cmd.push_back("-L" + p);
            // A wasm module has no RUNPATH: it loads nothing at run time.
            if (c.rpath && !wasm) {
                std::string entry = rpathEntry(p);
                if (!entry.empty()) { cmd.push_back("-Wl,-rpath," + entry); }
            }
        }
        for (const std::string& l : c.libraries) { cmd.push_back("-l" + l); }
    }
    // F68-198.  A post_linkage hook works on a fresh artifact and may write anything
    // beside it, so with one every build links.
    const std::string context = linkContext(c, cmd, objects, bundled, strip);
    const bool hooked = c.hooks.count("post_linkage") != 0;
    if (!hooked && fs::is_regular_file(output, ec) && readAll(linkRecord) == context + outputsState(outputs)) {
        say("  " + output.string() + " is up to date");
        return;
    }
    fs::remove(linkRecord, ec);
    if (c.outputType == "static_lib") {
        fs::remove(output, ec);                                // no member of a source that left
        fs::create_directories(output.parent_path(), ec);
    }
    run(cmd, c.env, file + ": linking " + outName);
    hook("post_linkage");
    say("built " + output.string());
    // F68-152: `--strip` takes the debug information out of the artifact
    // (strip --strip-debug, $STRIP).  Symbols stay: -rdynamic lookups, dlsym and
    // backtraces with function names keep working.  Without the flag the
    // artifact keeps everything, so debug builds and valgrind gates do not change.
    if (strip && (c.outputType == "executable" || c.outputType == "shared_lib")) {
        const char* const tool = std::getenv("STRIP");
        std::error_code sec;
        const auto before = fs::file_size(output, sec);
        run({tool != nullptr && *tool != 0 ? tool : "strip", "--strip-debug", output.string()}, c.env, file + ": stripping " + outName);
        say("stripped " + output.string() + ": " + std::to_string(before) + " → " +
            std::to_string(fs::file_size(output, sec)) + " bytes");
    }
    if (!hooked) {
        std::ofstream(linkRecord, std::ios::binary | std::ios::trunc) << context << outputsState(outputs);
    }
}

// spec/75 — run a configuration's entrypoint after a successful build.  Under the
// venv's environment ($AIML, $AIML_VENV, PATH; F75-2), set here and not read from
// $AIML_VENV/env, which names the old place of a venv that was moved; args are
// forwarded (F75-4) and the script's exit code becomes ours.  A path-form entrypoint
// (the string names a file) is run as `sh <script>`, otherwise the string is an inline
// sh snippet.  spawnWait inherits this process's environment, so $AIML_VENV reaches sh.
int32_t runEntrypoint(const Config& c, const std::vector<std::string>& args) {
    std::vector<std::string> env = c.env;
    const char* const v = std::getenv("AIML_VENV");
    if (v != nullptr && *v != 0 && isVenvRoot(v)) {
        const std::string bin = (fs::path(v) / "bin").string();
        const char* const p = std::getenv("PATH");
        env.push_back("AIML=" + bin + "/aiml");
        env.push_back("PATH=" + bin + (p != nullptr && *p != 0 ? ":" + std::string(p) : std::string()));
    }
    std::error_code ec;
    const bool isPath = fs::is_regular_file(c.entrypoint, ec);
    std::vector<std::string> cmd = {"sh", "-c"};
    if (isPath) {
        cmd.push_back("p=\"$1\"; shift; exec sh \"$p\" \"$@\"");
        cmd.push_back("aiml-entrypoint");   // $0
        cmd.push_back(c.entrypoint);        // $1, shifted off before the script sees "$@"
    } else {
        cmd.push_back(c.entrypoint);
        cmd.push_back("aiml-entrypoint");   // $0
    }
    for (const std::string& a : args) { cmd.push_back(a); }
    say("running entrypoint of " + c.name);
    return spawnWait(cmd, env, "", false);
}

bool isProjectFile(const fs::path& file) {
    try {
        YAML::Node d = YAML::LoadFile(file.string());
        // F68-136: an abstract configuration exists to be extended, --all leaves it out.
        const YAML::Node& doc = d;
        return doc.IsMap() && scalar(doc["$schema"]).rfind(kSchema, 0) == 0 && !isAbstract(doc);
    } catch (const std::exception&) {
        return false;
    }
}

int32_t usage() {
    std::cerr << "usage: aiml build [-c <config.json>]... [--all] [-j <n>] [-O<0..3>] [--clean] [--strip] [--run [-- args...]]   (spec/68 §7, spec/75)" << std::endl;
    std::cerr << "       aiml build gen-hooks [-c <config.json>]...   run the schema→model generator only (spec/77)" << std::endl;
    return 1;
}

}  // namespace

// spec/68 §13: `compile_commands.json` from the exodus project file(s).  A clang
// compilation database is an array of { directory, file, arguments, output }; we emit
// one entry per C/C++ translation unit, with the exact command `aiml build` would use
// (cCompileLine), so the database and the real build never disagree.
static std::string jsonString(const std::string& s) {
    std::string o = "\"";
    for (char ch : s) {
        switch (ch) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:   o += ch;     break;
        }
    }
    return o + "\"";
}

int32_t compileCommands(const std::vector<std::string>& configs, const std::string& outPath) {
    fs::path cwd = fs::current_path();
    std::string body;
    size_t units = 0;
    for (const std::string& file : configs) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            std::cerr << "aiml venv cdb: " << file << " is not there" << std::endl;
            return 1;
        }
        Config c;
        try { c = load(file); }
        catch (const Failure& f) { std::cerr << "aiml venv cdb: " << f.what << std::endl; return 1; }
        // The objects land where `aiml build` puts them: out/<name>/<src>.o (F68-83).
        fs::path dir = cwd / "out" / safeName(c.name);
        for (const std::string& src : c.sources) {
            if (!isCSource(fs::path(src).extension().string())) { continue; }   // clangd reads C/C++ only
            fs::path obj = objectBase(dir, src);
            obj.replace_extension(".o");
            std::vector<std::string> cmd = cCompileLine(c, src, obj);
            body += body.empty() ? "" : ",\n";
            body += "  {\n";
            body += "    \"directory\": " + jsonString(cwd.string()) + ",\n";
            body += "    \"file\": " + jsonString(fs::absolute(src).lexically_normal().string()) + ",\n";
            body += "    \"output\": " + jsonString(obj.lexically_normal().string()) + ",\n";
            body += "    \"arguments\": [";
            for (size_t i = 0; i < cmd.size(); ++i) { body += (i != 0 ? ", " : "") + jsonString(cmd[i]); }
            body += "]\n  }";
            ++units;
        }
    }
    std::ofstream os(outPath, std::ios::trunc);
    if (os) { os << "[\n" << body << (body.empty() ? "" : "\n") << "]\n"; }
    if (!os) { std::cerr << "aiml venv cdb: cannot write " << outPath << std::endl; return 1; }
    say("compile_commands.json: " + std::to_string(units) + " translation unit(s) → " + outPath);
    return 0;
}

std::string jsonText(const YAML::Node& node) { return toJson(node); }

std::vector<std::string> globFiles(const std::string& root, const std::string& pattern) {
    std::vector<std::string> segs;
    std::stringstream ss(pattern);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (!seg.empty() && seg != ".") { segs.push_back(seg); }
    }
    std::vector<std::string> found;
    globInto(root, segs, 0, found);
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    return found;
}

bool packageInputs(const std::string& config, std::string& licenseFile, std::vector<std::string>& payloads,
                   std::string& err) {
    try {
        std::vector<std::string> chain;
        const YAML::Node d = loadMerged(config, chain);
        licenseFile = scalar(d["license_file"]);
        const YAML::Node apt = d["apt_packages"];
        if (apt && apt.IsSequence()) {
            for (const auto& p : apt) {
                payloads.push_back((cacheRoot() / "apt" / scalar(p["name"]) / scalar(p["arch"], "amd64") /
                                    scalar(p["version"]) / "payload").string());
            }
        }
    } catch (const Failure& f) {
        err = f.what;
        return false;
    }
    return true;
}

// F68-199: the configurations of `--all`, what one depends on before it; otherwise the order
// given.  `byName` is project name → file.  Empty when the dependencies form a circle.
static std::vector<std::string> dependencyOrder(const std::vector<std::string>& files,
                                                const std::map<std::string, std::string>& byName,
                                                const std::map<std::string, std::vector<std::string>>& dependencies) {
    std::map<std::string, int32_t> open;                       // dependencies not built yet
    std::map<std::string, std::vector<std::string>> dependents;
    for (const std::string& file : files) {
        open[file] = 0;
    }
    for (const std::string& file : files) {
        for (const std::string& name : dependencies.at(file)) {
            const auto it = byName.find(name);
            if (it == byName.end() || it->second == file) { continue; }   // not built here
            ++open[file];
            dependents[it->second].push_back(file);
        }
    }
    std::vector<std::string> order;
    for (const std::string& file : files) {
        if (open[file] == 0) { order.push_back(file); }
    }
    for (size_t i = 0; i < order.size(); ++i) {
        const std::string done = order[i];
        for (const std::string& file : dependents[done]) {
            if (--open[file] == 0) { order.push_back(file); }
        }
    }
    if (order.size() != files.size()) { order.clear(); }
    return order;
}

int32_t command(int32_t argc, char** argv) {
    std::vector<std::string> configs;
    bool all = false;
    bool strip = false;
    bool clean = false;
    std::string optimizeArg;   // spec/70 F70-104: -O<n> for every .aiml compile
    bool run = false;
    std::vector<std::string> fwd;   // spec/75 F75-4: args after `--`, forwarded to the entrypoint
    int32_t jobs = 0;
    // spec/77: `aiml build gen-hooks [-c ...]` runs the schema→model generator standalone
    // (regenerate models without a full build), then exits.
    bool genHooksOnly = false;
    int32_t argStart = 0;
    if (argc > 0 && std::string(argv[0]) == "gen-hooks") { genHooksOnly = true; argStart = 1; }
    for (int32_t i = argStart; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "-c" || arg == "--config") && i + 1 < argc) { ++i; configs.push_back(argv[i]); }
        else if (arg == "--all") { all = true; }
        else if (arg == "--clean") { clean = true; }                         // F68-197
        else if (arg == "--strip") { strip = true; }                         // F68-152
        else if (optimizeLevelFromArg(arg) >= 0) { optimizeArg = arg; }         // spec/70 F70-104
        else if (arg == "--run") { run = true; }                             // spec/75 F75-3
        else if (arg == "--") { for (int32_t k = i + 1; k < argc; ++k) { fwd.push_back(argv[k]); } break; }
        else if ((arg == "-j" || arg == "--jobs") && i + 1 < argc) {   // F68-112
            try { ++i; jobs = std::stoi(argv[i]); } catch (const std::exception&) { return usage(); }
        }
        else { return usage(); }
    }
    if (all && !configs.empty()) { return usage(); }
    if (all) {
        std::error_code ec;
        std::vector<std::string> found;
        for (const auto& ent : fs::directory_iterator(fs::current_path(), ec)) {
            if (ent.path().extension() == ".json") {
                if (isProjectFile(ent.path())) { found.push_back(ent.path().filename().string()); }
            }
        }
        std::sort(found.begin(), found.end());
        if (found.empty()) {
            std::cerr << "aiml build: no project file (\"$schema\": \"" << kSchema
                      << "-1.0\") in " << fs::current_path().string() << std::endl;
            return 1;
        }
        configs = found;
    }
    if (configs.empty()) { configs.push_back("exodus.json"); }
    {   // F68-137: one name, one build — checked before anything is built.
        std::map<std::string, std::string> byName;
        std::map<std::string, std::vector<std::string>> dependencies;
        for (const std::string& file : configs) {
            std::error_code ec;
            if (!fs::is_regular_file(file, ec)) { continue; }   // reported below
            try {
                const Config c = load(file);
                const std::string name = c.name;
                dependencies[file] = c.dependencies;
                auto [it, fresh] = byName.emplace(name, file);
                if (!fresh) {
                    std::cerr << "aiml build: " << it->second << " and " << file << " are both named '"
                              << name << "' — they would build into the same out/" << name
                              << "/ (spec/68 F68-137)" << std::endl;
                    return 1;
                }
            } catch (const Failure& f) {
                std::cerr << "aiml build: " << f.what << std::endl;
                return 1;
            }
        }
        if (all) {
            configs = dependencyOrder(configs, byName, dependencies);
            if (configs.empty()) {
                std::cerr << "aiml build: --all: the dependencies of the configurations form a circle "
                             "(spec/68 F68-199)" << std::endl;
                return 1;
            }
        }
    }
    // spec/77: standalone generation — run the schema→model generator for each config and exit,
    // without compiling or linking.
    if (genHooksOnly) {
        for (const std::string& file : configs) {
            std::error_code ec;
            if (!fs::is_regular_file(file, ec)) {
                std::cerr << "aiml build gen-hooks: " << file << " is not there" << std::endl;
                return 1;
            }
            try {
                Config c = load(file);
                if (!c.schemedModel) {
                    std::cerr << "aiml build gen-hooks: " << file << " has no schemed_model (spec/77)" << std::endl;
                    continue;
                }
                bool hasC = false;
                for (const std::string& s : c.sources) { hasC = hasC || isCSource(fs::path(s).extension().string()); }
                const std::string genc = hasC ? compilerFromEnv() : c.compiler;
                const fs::path dir = fs::current_path() / "out" / safeName(c.name);
                runSchemaGen(c, dir, dir / c.name, file, genc);
            } catch (const Failure& f) {
                std::cerr << "aiml build gen-hooks: " << f.what << std::endl;
                return 1;
            }
        }
        return 0;
    }
    std::vector<std::string> failing;
    for (const std::string& file : configs) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            std::cerr << "aiml build: " << file << " is not there" << std::endl;
            return 1;
        }
        try {
            buildOne(file, jobs, strip, clean, optimizeArg);
        } catch (const Failure& f) {
            std::cerr << "aiml build: " << f.what << std::endl;
            if (!all) { return 1; }
            failing.push_back(file);                           // F68-199: the others are built
        }
    }
    if (!failing.empty()) {
        std::cerr << "aiml build: --all: " << failing.size() << " of " << configs.size() << " failed:";
        for (const std::string& file : failing) { std::cerr << " " << file; }
        std::cerr << std::endl;
        return 1;
    }
    // spec/75 F75-3: after every build has succeeded, run each configuration's
    // entrypoint on request; the first non-zero exit code is ours (F75-4).
    if (run) {
        for (const std::string& file : configs) {
            Config c;
            try { c = load(file); } catch (const Failure& f) {
                std::cerr << "aiml build: " << f.what << std::endl; return 1;
            }
            if (c.entrypoint.empty()) {
                std::cerr << "aiml build --run: " << file << " has no entrypoint (spec/75 F75-3)" << std::endl;
                return 1;
            }
            const int32_t rc = runEntrypoint(c, fwd);
            if (rc != 0) { return rc; }
        }
    }
    return 0;
}

}  // namespace build
}  // namespace aiml
