// venv.cpp — see venv.h (spec/68).
#include "../sys/untar_runtime.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "../sys/sha256.h"
#include "../sys/http_runtime.h"
#include "venv.h"
#include "venv_lock.h"

#include <array>
#include <dlfcn.h>
#include <sys/stat.h>
#include <zlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <vector>

#include <yaml-cpp/yaml.h>

#include "asset_scanner.h"
#include "venv_internal.h"
#include "build.h"   // spec/68 §13: `aiml venv cdb` → compile_commands.json

namespace fs = std::filesystem;

// §6.1 borrows the runtime the compiler already links (http_runtime.h,
// untar_runtime.h, included above): the HTTP client of
// spec/32_2 (binary-safe download, headers, redirects, TLS) and the untar of
// spec/33_2 §3.7a.  A second HTTP client in the compiler, or a dependency on
// curl, would be two ways of doing one thing.
namespace aiml {
namespace venv {

// The marker on the first line of <venv>/env (F68-13, F68-20).
static const char* const kMarker = "# aiml venv";

namespace {

bool isVenv(const fs::path& root) {
    std::ifstream in(root / "env");
    std::string first;
    bool venv = false;
    if (in) {
        if (std::getline(in, first)) { venv = first.rfind(kMarker, 0) == 0; }
    }
    return venv;
}

// The file this code was loaded from: the aiml binary or libaiml.so.
fs::path ownImage() {
    Dl_info info;
    if (dladdr(reinterpret_cast<void*>(&ownRoot), &info) == 0 || info.dli_fname == nullptr) { return {}; }
    // A shared object is named by the path it was loaded from; the main program by its
    // argv[0], which is relative when it was started via PATH.
    std::string name = info.dli_fname;
    std::error_code ec;
    fs::path p = fs::canonical(name.rfind('/', 0) == 0 ? name : std::string("/proc/self/exe"), ec);
    if (ec) {
        // An update may have replaced the file since this process started; its place is the same.
        static const std::string kGone = " (deleted)";
        std::string was = fs::read_symlink("/proc/self/exe", ec).string();
        if (!ec && was.size() > kGone.size() && was.compare(was.size() - kGone.size(), kGone.size(), kGone) == 0) {
            was.resize(was.size() - kGone.size());
            p = fs::canonical(was, ec);
        }
    }
    return ec ? fs::path() : p;
}

fs::path runningBinary() {
    std::error_code ec;
    fs::path p = fs::canonical("/proc/self/exe", ec);
    return ec ? fs::path() : p;
}

// F68-11: --runtime, else next to a venv compiler, else next to a build-tree compiler.
fs::path findRuntime(const fs::path& exe, const std::string& given) {
    if (!given.empty()) { return fs::is_regular_file(given) ? fs::absolute(given) : fs::path(); }
    fs::path dir = exe.parent_path();
    const std::array<fs::path, 2> candidates = {dir / "../lib/libaiml.so", dir / "../libaiml/libaiml.so"};
    for (const fs::path& cand : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(cand, ec)) { return fs::canonical(cand, ec); }
    }
    return {};
}

bool sameFile(const fs::path& lhs, const fs::path& rhs) {
    std::error_code ec;
    return fs::exists(rhs, ec) && fs::equivalent(lhs, rhs, ec);
}

// F68-12: write next to the target, then rename over it.
bool installFile(const fs::path& src, const fs::path& dst, fs::perms mode, std::string& err) {
    bool ret_val{};
    if (sameFile(src, dst)) {
        ret_val = true;
    } else {
        fs::path tmp = dst;
        tmp += ".tmp." + std::to_string(getpid());
        std::error_code ec;
        fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
        if (!ec) { fs::permissions(tmp, mode, ec); }
        if (!ec) { fs::rename(tmp, dst, ec); }
        if (ec) {
            fs::remove(tmp);
            err = "cannot install " + dst.string() + ": " + ec.message();
            ret_val = false;
        } else {
            ret_val = true;
        }
    }
    return ret_val;
}

bool writeText(const fs::path& dst, const std::string& text, std::string& err) {
    fs::path tmp = dst;
    tmp += ".tmp." + std::to_string(getpid());
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << text;
        if (!out) { err = "cannot write " + tmp.string(); return false; }
    }
    std::error_code ec;
    fs::rename(tmp, dst, ec);
    if (ec) { fs::remove(tmp); err = "cannot write " + dst.string() + ": " + ec.message(); }
    return !ec;
}

std::string envText(const std::string& root) {
    std::ostringstream ss;
    ss << kMarker << " — written by `aiml venv`; use with `. " << root << "/env`\n"
       << "export AIML_VENV='" << root << "'\n"
       << "export AIML='" << root << "/bin/aiml'\n"
       << "export PATH='" << root << "/bin'\"${PATH:+:$PATH}\"\n";
    return ss.str();
}

int32_t usage() {
    std::cerr << "usage: aiml venv create <dir> [--runtime <libaiml.so>]\n"
                 "       aiml venv install <name> (--git <url> [--ref <r>] | --path <dir>\n"
                 "                                       | --kontor <url> [--version <v>])\n"
                 "       aiml venv install --all --kontor <url>\n"
                 "       aiml venv publish [<name>] [--path <dir>] --kontor <url> [--overwrite]\n"
                 "       aiml venv publish --oci --kontor <url> [--tag <t>]... [--repo <r>] [--strip]\n"
                 "       aiml venv list | remove <name>\n"
                 "       aiml venv activate\n"
                 "       aiml venv service install <name> [--user] [--lan] | remove <name> [--user] | show <name> | list\n"
                 "       aiml venv asset install <name> (--kontor <url> --version <v> | --path <archive.tar.gz>)\n"
                 "       aiml venv asset publish <name> --version <v> --path <dir> --kontor <url> [--overwrite]\n"
                 "       aiml venv asset list | asset remove <name>\n"
                 "       aiml venv deps fetch [--config <exodus.json>]... [--cache <dir>]\n"
                 "       aiml venv cdb [--config <exodus.json>]... [-o compile_commands.json]\n"
                 "       aiml venv update [--check] [--version <v>] [--github <owner>/<repo>]\n"
                 "       aiml venv update --kontor <url> --version <v>\n"
                 "       aiml venv update --path <package.tar.gz>\n"
                 "  with a <venv>/kontor.env, --kontor is not needed (spec/68 §3.1)" << std::endl;
    return 1;
}

// ── §6: installing tools ──────────────────────────────────────────────────
//
// A tool is fetched, built WITH THIS VENV and only its results are placed.
// What gets placed is the repository's own business (`aiml.tool.json`,
// F68-54); the venv keeps a record of it (`aiml.installed.json`, F68-56) so
// that `list` and `remove` know exactly what they are talking about.

using detail::Manifest;   // what a repository declares (F68-54)

// What the venv remembers per installed tool (F68-56).
struct Record {
    std::string source;
    std::string commit;
    std::string version;
    std::vector<std::string> files;   // relative to the venv
};

// The venv a `aiml venv <verb>` works on (F68-3); empty for `create`.
fs::path gActiveRoot;

// The object cache (spec/29_2 §12) where a clone and its build live: the
// venv's own <venv>/__aiml_cache (F68-2), else what aimlCacheDir() names.
fs::path cacheRoot() {
    if (!gActiveRoot.empty()) { return gActiveRoot / "__aiml_cache"; }
    std::error_code ec;
    return fs::absolute(aimlCacheDir(), ec);
}

// Run a program — no shell, so nothing in a URL or a name is ever
// interpreted.  `out` captures stdout when given; otherwise the child keeps
// this process's stdout, and the build's output is simply passed through
// (F68-53).  Returns the exit code, 127 when the program was not found.
int32_t runProg(const std::vector<std::string>& args, const fs::path& cwd,
            const std::vector<std::string>& envAdd, std::string* out) {
    std::array<int32_t, 2> fds = {-1, -1};
    if (out != nullptr) {
        if (pipe(fds.data()) != 0) { return -1; }
    }
    const pid_t pid = fork();
    if (pid < 0) {
        if (out != nullptr) { static_cast<void>(close(fds[0])); static_cast<void>(close(fds[1])); }
        return -1;
    }
    if (pid == 0) {
        // Without the redirect the child's output would not reach the caller: give up.
        if (out != nullptr) { if (dup2(fds[1], 1) < 0) { _exit(127); } static_cast<void>(close(fds[0])); static_cast<void>(close(fds[1])); }
        if (!cwd.empty()) {
            if (chdir(cwd.c_str()) != 0) { _exit(127); }
        }
        for (const std::string& kv : envAdd) {
            const size_t eq = kv.find('=');
            if (eq != std::string::npos) {
                if (setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1) != 0) { _exit(127); }
            }
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const std::string& a : args) { argv.push_back(const_cast<char*>(a.c_str())); }
        argv.push_back(nullptr);
        static_cast<void>(execvp(argv[0], argv.data()));
        _exit(127);
    }
    if (out != nullptr) {
        static_cast<void>(close(fds[1]));
        std::array<char, 4096> buf{};
        ssize_t n{};
        for (n = read(fds[0], buf.data(), sizeof buf); n > 0; n = read(fds[0], buf.data(), sizeof buf)) { out->append(buf.data(), static_cast<size_t>(n)); }
        static_cast<void>(close(fds[0]));
    }
    int32_t status = 0;
    while (waitpid(pid, &status, 0) < 0 && aiml::rt::last_error() == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

bool allHex(const std::string& s) {
    bool ret_val{};
    bool ret_found = false;
    for (char c : s) {
        if (aiml::ascii_isxdigit(static_cast<unsigned char>(c)) == 0) { ret_val = false; ret_found = true; break; }
    }
    if (!ret_found) {
        ret_val = !s.empty();
    }
    return ret_val;
}

// F68-50: the ref becomes a commit BEFORE the clone, so what was built is
// written down.  A 40-hex ref is already one.
bool gitCommit(const std::string& url, const std::string& ref, std::string& sha, std::string& err) {
    std::string want = ref.empty() ? "HEAD" : ref;
    if (want.size() == 40 && allHex(want)) { sha = want; return true; }
    std::string out;
    const int32_t rc = runProg({"git", "ls-remote", url, want}, {}, {}, &out);
    if (rc == 127) { err = "git is not on PATH (F68-51)"; return false; }
    if (rc != 0) { err = "git ls-remote " + url + " failed (exit " + std::to_string(rc) + ")"; return false; }
    std::istringstream in(out);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string hex;
        if (ls >> hex && hex.size() == 40 && allHex(hex)) { sha = hex; return true; }
    }
    err = url + " has no ref '" + want + "'";
    return false;
}

// F68-50/52: fetch exactly that commit into the cache.  A directory that
// already holds it is reused — a second install does not clone again.
bool gitFetch(const std::string& url, const std::string& ref, const std::string& sha,
              const fs::path& dir, std::string& err) {
    std::error_code ec;
    if (fs::exists(dir / ".git", ec)) { return true; }          // already there
    fs::create_directories(dir, ec);
    if (ec) { err = "cannot create " + dir.string() + ": " + ec.message(); return false; }
    if (runProg({"git", "init", "-q", dir.string()}, {}, {}, nullptr) != 0) {
        err = "git init failed in " + dir.string();
        return false;
    }
    std::string want = ref.empty() ? "HEAD" : ref;
    if (runProg({"git", "-C", dir.string(), "fetch", "-q", "--depth", "1", url, want},
                {}, {}, nullptr) != 0) {
        err = "git fetch " + url + " " + want + " failed";
        return false;
    }
    std::string head;
    if (runProg({"git", "-C", dir.string(), "rev-parse", "FETCH_HEAD"}, {}, {}, &head) != 0) {
        err = "cannot read FETCH_HEAD in " + dir.string();
        return false;
    }
    while (!head.empty() && (head.back() == '\n' || head.back() == '\r')) { head.pop_back(); }
    if (head != sha) {
        // Between resolving and fetching, the ref moved.  Saying so is better
        // than recording a commit that is not what was built.
        err = "'" + want + "' moved while installing (" + sha + " → " + head + "); try again";
        return false;
    }
    if (runProg({"git", "-C", dir.string(), "checkout", "-q", "--detach", "FETCH_HEAD"},
                {}, {}, nullptr) != 0) {
        err = "git checkout failed in " + dir.string();
        return false;
    }
    return true;
}

std::vector<std::string> strList(const YAML::Node& node) {
    std::vector<std::string> out;
    if (node && node.IsSequence()) {
        for (const auto& item : node) {
            if (item.IsScalar()) { out.push_back(item.as<std::string>()); }
        }
    }
    return out;
}

// F68-54: the repository says what to install.  No file, no guessing.
bool readManifest(const fs::path& root, Manifest& man, std::string& err) {
    fs::path file = root / "aiml.tool.json";
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        err = root.string() + " has no aiml.tool.json — a venv cannot guess what to install "
              "(spec/68 F68-54)";
        return false;
    }
    try {
        YAML::Node doc = YAML::LoadFile(file.string());   // JSON is YAML
        if (doc["name"]) { man.name = doc["name"].as<std::string>(); }
        if (doc["version"]) { man.version = doc["version"].as<std::string>(); }
        if (doc["package"]) { man.package = doc["package"].as<std::string>(); }
        man.programs = strList(doc["programs"]);
        man.libraries = strList(doc["libraries"]);
        man.configs = strList(doc["configs"]);
        // F68-54a: a list of {from, to}; without `to` the path stays the same.
        YAML::Node files = doc["files"];
        if (files) {
            if (!files.IsSequence()) {
                err = file.string() + ": \"files\" is a list of {\"from\", \"to\"} (spec/68 F68-54a)";
                return false;
            }
            for (const auto& item : files) {
                const bool ok = item.IsMap() && item["from"] && item["from"].IsScalar() &&
                                !item["from"].as<std::string>().empty() &&
                                (!item["to"] || (item["to"].IsScalar() && !item["to"].as<std::string>().empty()));
                if (!ok) {
                    err = file.string() + ": every entry of \"files\" needs \"from\", and \"to\" is a path "
                          "(spec/68 F68-54a)";
                    return false;
                }
                man.files.emplace_back(item["from"].as<std::string>(),
                                       item["to"] ? item["to"].as<std::string>() : std::string());
            }
        }
        if (doc["service"]) {                                  // F68-190
            man.services = aiml::build::jsonText(doc["service"]);
            std::string why;
            if (!checkServices(man.services, why)) { err = file.string() + ": " + why; return false; }
        }
    } catch (const std::exception& e) {
        err = file.string() + ": " + e.what();
        return false;
    }
    if (man.name.empty()) { err = file.string() + " has no \"name\""; return false; }
    return true;
}

// F68-54a: `files` with its directories and patterns resolved to single files, so the
// record of an install names every one of them.  Targets are checked here, sources too;
// nothing is copied.
bool resolveFiles(const fs::path& srcDir, const Manifest& man, std::vector<detail::FileEntry>& out,
                  std::string& err) {
    std::error_code ec;
    std::map<std::string, std::string> targets;   // target → the source that claimed it
    auto climbs = [](const std::string& p) {
        const fs::path path(p);
        bool up = path.is_absolute();
        for (const auto& part : path) { up = up || part == ".."; }
        return up;
    };
    for (const auto& entry : man.files) {
        const std::string& from = entry.first;
        std::string to = entry.second;
        if (climbs(from)) {
            err = "aiml.tool.json: \"from\": \"" + from + "\" — a path inside the project (spec/68 F68-54a)";
            return false;
        }
        std::vector<std::pair<fs::path, std::string>> found;   // file → target
        const size_t wild = from.find_first_of("*?[");
        if (wild != std::string::npos) {
            // The directories from the first wildcard on are kept below `to`.
            const size_t slash = from.rfind('/', wild);
            const std::string prefix = slash == std::string::npos ? std::string() : from.substr(0, slash);
            const fs::path base = prefix.empty() ? srcDir : srcDir / prefix;
            const std::string under = to.empty() ? prefix : to;
            const std::vector<std::string> hits = aiml::build::globFiles(srcDir.string(), from);
            for (const std::string& hit : hits) {
                found.emplace_back(hit, (fs::path(under) / fs::path(hit).lexically_relative(base)).generic_string());
            }
            if (found.empty()) {
                err = "aiml.tool.json: the pattern '" + from + "' matches no file (spec/68 F68-54a)";
                return false;
            }
        } else if (fs::is_directory(srcDir / from, ec)) {
            const fs::path base = (srcDir / from).lexically_normal();
            const std::string under = to.empty() ? from : to;
            for (auto it = fs::recursive_directory_iterator(base, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_directory(ec)) {
                    if (it->path().filename() == ".git") { it.disable_recursion_pending(); }
                    continue;
                }
                if (!it->is_regular_file(ec)) { continue; }
                found.emplace_back(it->path(),
                                   (fs::path(under) / it->path().lexically_relative(base)).generic_string());
            }
            if (found.empty()) {
                err = "aiml.tool.json: the directory '" + from + "' holds no file (spec/68 F68-54a)";
                return false;
            }
        } else {
            const fs::path file = srcDir / from;
            if (!fs::is_regular_file(file, ec)) {
                err = "aiml.tool.json names the file '" + from + "', but there is no " + file.string() +
                      " (spec/68 F68-54a)";
                return false;
            }
            if (to.empty()) { to = from; }
            else if (to.back() == '/') { to += file.filename().string(); }
            found.emplace_back(file, to);
        }
        for (const auto& f : found) {
            const fs::path norm = fs::path(f.second).lexically_normal();
            const std::string rel = norm.generic_string();
            // The two files that say what the venv is and whom it trusts are nobody's to bring.
            if (climbs(f.second) || rel.empty() || rel == "." || rel.back() == '/' || rel == "env" ||
                rel == "kontor.env" || rel == ".lock" || rel.rfind(".lock/", 0) == 0) {
                err = "aiml.tool.json: \"to\": \"" + entry.second + "\" — a file goes inside the venv, and env, "
                      "kontor.env and .lock are the venv's own (spec/68 F68-54a)";
                return false;
            }
            const auto claim = targets.emplace(rel, f.first.string());
            if (!claim.second) {
                err = "aiml.tool.json places two files at " + rel + ": " + claim.first->second + " and " +
                      f.first.string() + " (spec/68 F68-54a)";
                return false;
            }
            out.push_back({f.first, rel});
        }
    }
    return true;
}

// F68-53: a tool whose build configuration names somebody's build tree would
// be built by a foreign compiler.  Refused, with the way out.
bool configsUseVenv(const fs::path& root, std::string& err) {
    std::error_code ec;
    for (const auto& ent : fs::directory_iterator(root, ec)) {
        if (ec) { break; }
        const fs::path& file = ent.path();
        if (file.extension() != ".json") { continue; }
        std::string base = file.filename().string();
        if (base.rfind("exodus", 0) != 0) { continue; }
        try {
            YAML::Node doc = YAML::LoadFile(file.string());
            const YAML::Node comp = doc["compiler"];
            if (!comp || !comp["name"]) { continue; }
            std::string name = comp["name"].as<std::string>();
            if (name.find("$AIML") != std::string::npos) { continue; }
            if (name.find('/') == std::string::npos) { continue; }   // a bare name: PATH decides
            err = base + " names the compiler as '" + name + "' — a path into a build tree. "
                  "A tool is built with the venv it will live in: write \"$AIML\" and "
                  "\"$AIML_VENV/lib\" (spec/68 F68-23)";
            return false;
        } catch (const std::exception&) {
            continue;   // not our file to judge
        }
    }
    return true;
}

std::string jsonEscape(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '\\' || c == '"') { out += '\\'; }
        out += c;
    }
    return out;
}

// ── the two tables of a venv ──────────────────────────────────────────────

// aiml.packages.json: read every entry with all its scalar fields, so that
// rewriting it keeps what somebody else put there (a sha256 pin, say).
using Table = std::map<std::string, std::map<std::string, std::string>>;

Table readTable(const fs::path& file) {
    Table t;
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) { return t; }
    try {
        YAML::Node doc = YAML::LoadFile(file.string());
        YAML::Node pkgs = doc["packages"];
        if (!pkgs || !pkgs.IsMap()) { return t; }
        for (const auto& kv : pkgs) {
            std::string name = kv.first.as<std::string>();
            if (kv.second.IsScalar()) { t[name]["path"] = kv.second.as<std::string>(); continue; }
            if (!kv.second.IsMap()) { continue; }
            for (const auto& field : kv.second) {
                if (field.second.IsScalar()) {
                    t[name][field.first.as<std::string>()] = field.second.as<std::string>();
                }
            }
        }
    } catch (const std::exception&) {}
    return t;
}

bool writeTable(const fs::path& file, const Table& t, std::string& err) {
    std::ostringstream ss;
    ss << "{\"packages\": {";
    bool firstPkg = true;
    for (const auto& pkg : t) {
        ss << (firstPkg ? "\n  " : ",\n  ") << "\"" << jsonEscape(pkg.first) << "\": {";
        firstPkg = false;
        bool firstField = true;
        for (const auto& field : pkg.second) {
            ss << (firstField ? "" : ", ") << "\"" << jsonEscape(field.first) << "\": \""
               << jsonEscape(field.second) << "\"";
            firstField = false;
        }
        ss << "}";
    }
    ss << (firstPkg ? "}}\n" : "\n}}\n");
    return writeText(file, ss.str(), err);
}

using Records = std::map<std::string, Record>;

Records readRecords(const fs::path& file) {
    Records r;
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) { return r; }
    try {
        YAML::Node doc = YAML::LoadFile(file.string());
        YAML::Node tools = doc["tools"];
        if (!tools || !tools.IsMap()) { return r; }
        for (const auto& kv : tools) {
            Record rec;
            const YAML::Node& v = kv.second;
            if (v["source"]) { rec.source = v["source"].as<std::string>(); }
            if (v["commit"]) { rec.commit = v["commit"].as<std::string>(); }
            if (v["version"]) { rec.version = v["version"].as<std::string>(); }
            rec.files = strList(v["files"]);
            r[kv.first.as<std::string>()] = rec;
        }
    } catch (const std::exception&) {}
    return r;
}

bool writeRecords(const fs::path& file, const Records& r, std::string& err) {
    std::ostringstream ss;
    ss << "{\"tools\": {";
    bool first = true;
    for (const auto& kv : r) {
        ss << (first ? "\n  " : ",\n  ") << "\"" << jsonEscape(kv.first) << "\": {"
           << "\"source\": \"" << jsonEscape(kv.second.source) << "\", "
           << "\"commit\": \"" << jsonEscape(kv.second.commit) << "\", "
           << "\"version\": \"" << jsonEscape(kv.second.version) << "\", "
           << "\"files\": [";
        first = false;
        bool firstFile = true;
        for (const std::string& f : kv.second.files) {
            ss << (firstFile ? "\"" : ", \"") << jsonEscape(f) << "\"";
            firstFile = false;
        }
        ss << "]}";
    }
    ss << (first ? "}}\n" : "\n}}\n");
    return writeText(file, ss.str(), err);
}

// F68-54: the package directory may be the repository root ("."), and a
// repository root also holds what the BUILD left there.  Those are not part
// of the package, and a venv is a layer: copying `out/` and the caches in
// would make it bigger than the tool and different on every machine.
bool skipInPackage(const std::string& name) {
    static const std::array<const char*, 5> kSkip = {".git", "out", "build", "__aiml_cache", "__exodus_cache"};
    bool ret_val{};
    bool ret_found = false;
    for (const char* s : kSkip) {
        if (name == s) { ret_val = true; ret_found = true; break; }
    }
    if (!ret_found) {
        ret_val = name.size() > 2 && name.compare(name.size() - 2, 2, ".o") == 0;
    }
    return ret_val;
}

// `skipPaths` are the build outputs this install places itself: a program
// already in `bin/` has no business being shipped a second time inside the
// package.
bool copyPackage(const fs::path& from, const fs::path& to,
                 const std::vector<fs::path>& skipPaths, std::string& err) {
    std::error_code ec;
    fs::create_directories(to, ec);
    if (ec) { err = "cannot create " + to.string() + ": " + ec.message(); return false; }
    for (const auto& ent : fs::directory_iterator(from, ec)) {
        if (ec) { err = "cannot read " + from.string() + ": " + ec.message(); return false; }
        std::string name = ent.path().filename().string();
        if (skipInPackage(name)) { continue; }
        bool isOutput = false;
        for (const fs::path& skip : skipPaths) {
            std::error_code same;
            if (fs::equivalent(ent.path(), skip, same) && !same) { isOutput = true; }
        }
        if (isOutput) { continue; }
        if (ent.is_directory()) {
            if (!copyPackage(ent.path(), to / name, skipPaths, err)) { return false; }
            continue;
        }
        fs::copy_file(ent.path(), to / name, fs::copy_options::overwrite_existing, ec);
        if (ec) { err = "cannot copy " + ent.path().string() + ": " + ec.message(); return false; }
    }
    return true;
}

// F68-55: the copy keeps the RUNPATH its build gave it.  Checked, not
// patched: whoever installs must not quietly rewrite a binary.
//
// Asked only of a file that needs the venv's runtime.  A file that needs
// nothing of ours is relocatable without any RUNPATH — cosmos' librt_shim.so
// needs libc and nothing else, and warning about that would be noise that
// teaches people to ignore warnings.
bool runpathOk(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    bool ret_val = true;
    if (in) {
        std::string blob((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (blob.find("libaiml.so") != std::string::npos) {
            ret_val = blob.find("$ORIGIN") != std::string::npos;
        }
    }
    return ret_val;
}

int32_t fail(const std::string& msg) {
    std::cerr << "aiml venv: " << msg << std::endl;
    return 1;
}

fs::path tableFile(const fs::path& root);

// F68-139: the aiml libraries that come with the compiler (`lib/aiml-builtin/<name>/` of a
// release, from the repository's `lib/<name>/`) are placed into the venv the same way and are
// entered into its package table as `@<name>` — `- import: "@ui_test/ui_test.aiml"`.  An entry
// of that name that is not a built-in one (a tool installed under it) is left alone.
bool placeBuiltinLibs(const fs::path& srcLib, const fs::path& root, const std::string& version,
                      std::string& err) {
    std::error_code ec;
    const fs::path from = srcLib / "aiml-builtin";
    if (!fs::is_directory(from, ec)) { return true; }            // a runtime without any: nothing
    const fs::path to = root / "lib" / "aiml-builtin";
    Table table = readTable(tableFile(root));
    using fs::perms;
    const perms data = perms::owner_read | perms::owner_write | perms::group_read | perms::others_read;
    for (const auto& lib : fs::directory_iterator(from, ec)) {
        if (!lib.is_directory(ec)) { continue; }
        const std::string name = lib.path().filename().string();
        const std::string rel = "../aiml-builtin/" + name;
        auto have = table.find(name);
        if (have != table.end() && have->second["path"] != rel) { continue; }   // not ours
        if (fs::equivalent(lib.path(), to / name, ec)) { continue; }           // a venv from itself
        fs::remove_all(to / name, ec);
        for (auto it = fs::recursive_directory_iterator(lib.path(), ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) { continue; }
            const fs::path dst = to / name / fs::relative(it->path(), lib.path(), ec);
            fs::create_directories(dst.parent_path(), ec);
            if (!installFile(it->path(), dst, data, err)) { return false; }
        }
        table[name]["path"] = rel;
        if (!version.empty()) { table[name]["version"] = version; }
    }
    return writeTable(tableFile(root), table, err);
}

// ── §6 verbs ──────────────────────────────────────────────────────────────

fs::path tableFile(const fs::path& root) { return root / "lib" / "aiml" / "aiml.packages.json"; }
fs::path recordFile(const fs::path& root) { return root / "lib" / "aiml" / "aiml.installed.json"; }

// F68-56: remove exactly what was placed — a directory as a whole, a file as
// a file, and nothing that is not in the record.  A file another install lists
// too (a library both load, F68-58a) stays for that one.
void dropFiles(const fs::path& root, const Record& rec, const std::map<std::string, Record>& all,
               const std::string& self) {
    std::error_code ec;
    for (const std::string& rel : rec.files) {
        bool shared = false;
        for (const auto& other : all) {
            if (other.first != self &&
                std::find(other.second.files.begin(), other.second.files.end(), rel) != other.second.files.end()) {
                shared = true;
            }
        }
        if (shared) { continue; }
        fs::path at = root / rel;
        if (fs::is_directory(at, ec)) { fs::remove_all(at, ec); }
        else { fs::remove(at, ec); }
        // F68-54a: a placed file takes the directories it leaves empty with it, up to the
        // venv's own ones.
        fs::path dir = at.parent_path();
        while (dir != root && dir != root / "bin" && dir != root / "lib" && dir != root / "lib" / "aiml" &&
               dir != root / "assets" && dir.string().size() > root.string().size() &&
               fs::is_directory(dir, ec) && fs::is_empty(dir, ec)) {
            fs::remove(dir, ec);
            dir = dir.parent_path();
        }
    }
}

int32_t cmdList(const fs::path& root) {
    Records recs = readRecords(recordFile(root));
    int32_t ret_val{};
    if (recs.empty()) {
        std::cout << "no tools installed in " << root.string() << std::endl;
        ret_val = 0;
    } else {
        for (const auto& kv : recs) {
            const Record& r = kv.second;
            std::cout << kv.first;
            if (!r.version.empty()) { std::cout << " " << r.version; }
            std::cout << "  " << r.source;
            if (!r.commit.empty()) { std::cout << " @ " << r.commit; }
            else { std::cout << "  (unreproducible: a local tree, F68-50)"; }
            std::cout << "  " << r.files.size() << " file(s)" << std::endl;
        }
        ret_val = 0;
    }
    return ret_val;
}

int32_t cmdRemove(const fs::path& root, const std::string& name) {
    const VenvChange change(root, "aiml venv remove " + name);
    if (!change.ok()) { return fail(change.why()); }
    fs::path recAt = recordFile(root);
    Records recs = readRecords(recAt);
    auto it = recs.find(name);
    int32_t ret_val{};
    if (it == recs.end()) {
        ret_val = fail("'" + name + "' is not installed in " + root.string());
    } else {
        dropFiles(root, it->second, recs, name);
        recs.erase(it);
        Table table = readTable(tableFile(root));
        table.erase(name);
        std::string err;
        if (!writeTable(tableFile(root), table, err)) {
            ret_val = fail(err);
        } else {
            if (!writeRecords(recAt, recs, err)) {
                ret_val = fail(err);
            } else {
                std::cout << "removed " << name << " from " << root.string() << std::endl;
                ret_val = 0;
            }
        }
    }
    return ret_val;
}

// ── §3.1: <venv>/kontor.env ───────────────────────────────────────────────
//
// A venv with this file knows one kontor, and only that one (F68-180/181).  The token
// stays in this process: it is sent to kontor and to nobody else, and no program aiml
// starts (a build, a hook) finds it in its environment because of this file.

struct KontorEnv {
    bool present = false;
    std::string url;
    std::string token;
};
KontorEnv gKontor;

std::string kontorToken() {
    std::string ret_val = gKontor.token;
    if (!gKontor.present) {
        const char* const v = std::getenv("KONTOR_TOKEN");
        ret_val = v != nullptr ? v : "";
    }
    return ret_val;
}

// KEY=value lines, `export ` and one pair of quotes allowed, # comments.  Nothing is expanded.
bool loadKontorEnv(const fs::path& root, std::string& err) {
    gKontor = KontorEnv{};
    const fs::path file = root / "kontor.env";
    std::error_code ec;
    if (!fs::exists(file, ec)) { return true; }
    std::ifstream in(file);
    if (!in) { err = "cannot read " + file.string() + " (spec/68 F68-180)"; return false; }
    std::string ca;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && aiml::ascii_isspace(static_cast<unsigned char>(line.back())) != 0) { line.pop_back(); }
        line.erase(0, std::min(line.find_first_not_of(" \t"), line.size()));
        if (line.rfind("export ", 0) == 0) { line.erase(0, 7); }
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) { continue; }
        std::string value = line.substr(eq + 1);
        if (value.size() >= 2 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0]) {
            value = value.substr(1, value.size() - 2);
        }
        const std::string key = line.substr(0, eq);
        if (key == "KONTOR_URL") { gKontor.url = value; }
        else if (key == "KONTOR_TOKEN") { gKontor.token = value; }
        else if (key == "KONTOR_CA") { ca = value; }
    }
    if (gKontor.url.empty()) {
        gKontor = KontorEnv{};
        err = file.string() + " has no KONTOR_URL (spec/68 F68-180)";
        return false;
    }
    gKontor.present = true;
    if (!ca.empty()) {                                        // relative: next to the file
        const fs::path caFile = fs::path(ca).is_absolute() ? fs::path(ca) : root / ca;
        if (!fs::is_regular_file(caFile, ec)) {
            err = file.string() + ": KONTOR_CA " + caFile.string() + " is not there (spec/68 F68-180)";
            return false;
        }
        static_cast<void>(setenv("AIML_WSS_CA", caFile.c_str(), 1));
    }
    const fs::perms others = fs::perms::group_all | fs::perms::others_all;
    if ((fs::status(file, ec).permissions() & others) != fs::perms::none) {
        std::cerr << "aiml venv: warning: " << file.string() << " holds a token and others may read it — "
                     "chmod 600 (spec/68 F68-180)" << std::endl;
    }
    return true;
}

// F68-181: with a kontor.env its kontor is the one, whatever --kontor says.
std::string chosenKontor(const std::string& given) {
    if (!gKontor.present) { return given; }
    auto bare = [](std::string u) { while (!u.empty() && u.back() == '/') { u.pop_back(); } return u; };
    if (!given.empty() && bare(given) != bare(gKontor.url)) {
        std::cerr << "aiml venv: --kontor " << given << " is ignored — kontor.env of this venv names "
                  << gKontor.url << " (spec/68 F68-181)" << std::endl;
    }
    return gKontor.url;
}

// ── §6.1: kontor as a source ──────────────────────────────────────────────

// One request.  `bodyFile` non-empty: the request body is streamed from that
// file (a PUT of §6.3).  `toFile` empty: the answer's body comes back in `body`;
// otherwise a 2xx body is streamed into that file (the package, binary) and
// any other answer stays in `body`.  `status` is the HTTP status, 0 when there
// was no answer at all (then `err` says why and the call returns false).
// F68-63: a token goes into the request, never onto a command line.
bool httpCall(const std::string& method, const std::string& url, const fs::path& bodyFile,
              const fs::path& toFile, int32_t& status, std::string& body, std::string& err,
              const std::vector<std::pair<std::string, std::string>>& headers = {},
              bool kontorAuth = true, int32_t timeoutMs = 120000) {
    status = 0;
    void* const u = aiml_url_parse(url.c_str());
    if (u == nullptr) { err = "not a URL: " + url; return false; }
    void* const req = aiml_http_new_request(method.c_str(), u);
    if (req == nullptr) { err = "cannot build a request for " + url; return false; }
    const std::string token = kontorAuth ? kontorToken() : std::string();   // never to another host
    if (!token.empty()) {
        aiml_http_header_put(static_cast<AimlHttpMap*>(aiml_http_client_get_headers(req)), "Authorization",
                          ("Bearer " + token).c_str());
    }
    for (const auto& h : headers) {
        aiml_http_header_put(static_cast<AimlHttpMap*>(aiml_http_client_get_headers(req)), h.first.c_str(), h.second.c_str());
    }
    if (!bodyFile.empty()) { aiml_http_client_set_body_file(req, bodyFile.string().c_str()); }
    if (!toFile.empty()) { aiml_http_client_set_download_to(req, toFile.string().c_str()); }
    aiml_http_client_set_timeout(req, timeoutMs);
    void* const resp = aiml_http_client_send(req);
    if (resp == nullptr) {
        char* const why = aiml_http_last_error();
        err = url + ": " + (why != nullptr && *why != 0 ? why : "no answer");
        aiml_http_client_free(req);
        return false;
    }
    status = aiml_http_resp_status(resp);
    char* const text = aiml_http_resp_body(resp);
    body = text != nullptr ? text : "";
    aiml_http_resp_free(resp);
    aiml_http_client_free(req);
    return true;
}

// One GET that must be answered with 200.
bool httpGet(const std::string& url, const fs::path& toFile, std::string& body,
             std::string& err) {
    int32_t status = 0;
    std::string answer;
    if (!httpCall("GET", url, {}, toFile, status, answer, err)) { return false; }
    if (status != 200) {
        err = url + ": HTTP " + std::to_string(status);
        return false;
    }
    if (toFile.empty()) { body = answer; }
    return true;
}

std::string kontorBase(const std::string& url) {
    std::string base = url;
    while (!base.empty() && base.back() == '/') { base.pop_back(); }
    return base;
}

// F68-61: which version is the newest — the answer kontor gives its own graph.
// `want` empty: every project (F68-66).
bool kontorGraph(const std::string& base, const std::string& want,
                 std::vector<std::pair<std::string, std::string>>& out, std::string& err) {
    std::string body;
    if (!httpGet(base + "/api/v1/graph", {}, body, err)) { return false; }
    try {
        YAML::Node doc = YAML::Load(body);           // JSON is YAML
        YAML::Node projects = doc["projects"];
        if (!projects || !projects.IsSequence()) {
            err = base + "/api/v1/graph: no \"projects\" in the answer";
            return false;
        }
        for (const auto& p : projects) {
            if (!p["name"] || !p["version"]) { continue; }
            std::string pn = p["name"].as<std::string>();
            std::string pv = p["version"].as<std::string>();
            if (want.empty() || pn == want) { out.emplace_back(pn, pv); }
        }
    } catch (const std::exception& e) {
        err = base + "/api/v1/graph: " + e.what();
        return false;
    }
    if (!want.empty() && out.empty()) {
        err = "kontor at " + base + " does not know a project '" + want + "'";
        return false;
    }
    return true;
}

// F68-62: manifest, then the package into the cache, unpacked to the one tree
// it contains.  `digest` is what was built (F68-65).
bool kontorFetch(const std::string& base, const std::string& name, const std::string& version,
                 fs::path& srcDir, std::string& digest, std::string& err) {
    std::string prefix = base + "/exodus/" + name + "/" + version;
    std::string manifest;
    if (!httpGet(prefix + "/exodus.json", {}, manifest, err)) { return false; }

    std::error_code ec;
    fs::path at = cacheRoot() / "venv_tools" / name / ("kontor-" + version);
    fs::create_directories(at, ec);
    if (ec) { err = "cannot make " + at.string() + ": " + ec.message(); return false; }
    fs::path archive = at / "package.tar.gz";
    std::string unused;
    if (!httpGet(prefix + "/package", archive, unused, err)) { return false; }

    char* const hex = aiml_sha256_file(archive.string().c_str());
    digest = hex != nullptr && *hex != 0 ? std::string("sha256:") + hex : std::string();
    if (digest.empty()) { err = "cannot read back " + archive.string(); return false; }

    fs::path tree = at / "tree";
    fs::remove_all(tree, ec);
    fs::create_directories(tree, ec);
    const int32_t rc = aiml_compress_untar(archive.string().c_str(), tree.string().c_str());
    if (rc != 0) {
        err = archive.string() + ": not a readable tar.gz (compress.untar " +
              std::to_string(rc) + ")";
        return false;
    }
    // F68-62: exactly one directory, and that is the tree.
    std::vector<fs::path> top;
    for (const auto& ent : fs::directory_iterator(tree, ec)) { top.push_back(ent.path()); }
    if (top.size() != 1 || !fs::is_directory(top[0], ec)) {
        err = "the package of " + name + "@" + version + " unpacks to " +
              std::to_string(top.size()) + " entries — one directory is expected";
        return false;
    }
    srcDir = top[0];
    return true;
}

int32_t cmdInstall(const fs::path& root, const std::string& name, const std::string& gitUrl,
               const std::string& ref, const std::string& localPath, const std::string& kontorUrl,
               const std::string& wantVersion);

// F68-66: every project kontor has, at its newest version.  What is no aiml
// tool is skipped, not failed — kontor is a repository for exodus projects.
int32_t cmdInstallAll(const fs::path& root, const std::string& kontorUrl) {
    if (kontorUrl.empty()) {
        return fail("install --all needs a source: --kontor <url> (spec/68 F68-66) or --path <dir> "
                    "(F68-68)");
    }
    std::string base = kontorBase(kontorUrl);
    std::string err;
    std::vector<std::pair<std::string, std::string>> projects;
    if (!kontorGraph(base, "", projects, err)) { return fail(err); }
    if (projects.empty()) {
        std::cout << "kontor at " << base << " holds no project" << std::endl;
        return 0;
    }
    int32_t installed = 0;
    int32_t skipped = 0;
    int32_t failed = 0;
    for (const auto& p : projects) {
        // Looked at before installing, which fetches the archive a second
        // time: kontor may serve other bytes under the same version, so a
        // cached archive is no answer to "what is there now".
        fs::path probe;
        std::string digest;
        if (!kontorFetch(base, p.first, p.second, probe, digest, err)) {
            std::cout << "  ! " << p.first << " " << p.second << ": " << err << std::endl;
            ++failed;
            continue;
        }
        std::error_code ec;
        if (!fs::is_regular_file(probe / "aiml.tool.json", ec)) {
            std::cout << "  - " << p.first << " " << p.second
                      << ": no aiml.tool.json — not an aiml tool" << std::endl;
            ++skipped;
            continue;
        }
        if (cmdInstall(root, p.first, "", "", "", base, p.second) == 0) { ++installed; }
        else { ++failed; }
    }
    std::cout << installed << " installed, " << skipped << " skipped, " << failed << " failed"
              << std::endl;
    return failed == 0 ? 0 : 1;
}

int32_t cmdInstall(const fs::path& root, const std::string& name, const std::string& gitUrl,
               const std::string& ref, const std::string& localPath, const std::string& kontorUrl,
               const std::string& wantVersion);

// F68-68: every tool in a local directory — the directory itself, or each one in it.
int32_t cmdInstallAllPath(const fs::path& root, const std::string& pathArg) {
    std::error_code ec;
    fs::path dir = fs::weakly_canonical(fs::absolute(pathArg), ec);
    int32_t ret_val{};
    if (ec || !fs::is_directory(dir, ec)) {
        ret_val = fail("--path " + pathArg + ": not a directory");
    } else {
        std::vector<fs::path> tools;
        if (fs::is_regular_file(dir / "aiml.tool.json", ec)) {
            tools.push_back(dir);
        } else {
            for (const auto& ent : fs::directory_iterator(dir, ec)) {
                if (ent.is_directory(ec)) { tools.push_back(ent.path()); }
            }
            std::sort(tools.begin(), tools.end());
        }
        int32_t installed = 0;
        int32_t skipped = 0;
        int32_t failed = 0;
        for (const fs::path& t : tools) {
            if (!fs::is_regular_file(t / "aiml.tool.json", ec)) {
                std::cout << "  - " << t.filename().string() << ": no aiml.tool.json — not an aiml tool"
                          << std::endl;
                ++skipped;
                continue;
            }
            Manifest man;
            std::string err;
            if (!venv::readManifest(t, man, err)) {
                std::cout << "  ! " << t.filename().string() << ": " << err << std::endl;
                ++failed;
                continue;
            }
            if (cmdInstall(root, man.name, "", "", t.string(), "", "") == 0) { ++installed; }
            else { ++failed; }
        }
        std::cout << installed << " installed, " << skipped << " skipped, " << failed << " failed"
                  << std::endl;
        ret_val = failed == 0 ? 0 : 1;
    }
    return ret_val;
}

// F68-50…57: fetch, build with this venv, place the results.
int32_t cmdInstall(const fs::path& root, const std::string& name, const std::string& gitUrl,
               const std::string& ref, const std::string& localPath, const std::string& kontorUrl,
               const std::string& wantVersion) {
    const int32_t sources = (!gitUrl.empty() ? 1 : 0) + (!localPath.empty() ? 1 : 0) +
                  (!kontorUrl.empty() ? 1 : 0);
    if (name.empty() || sources != 1) { return usage(); }

    fs::path recAt = recordFile(root);
    Records recs = readRecords(recAt);

    std::string source;
    std::string commit;
    fs::path srcDir;
    std::error_code ec;
    if (!gitUrl.empty()) {
        std::string err;
        if (!gitCommit(gitUrl, ref, commit, err)) { return fail(err); }
        source = "git:" + gitUrl;
        // F68-57: the same commit with its files in place is a no-op — and a
        // real one: nothing is fetched and nothing is built.
        auto have = recs.find(name);
        if (have != recs.end() && have->second.commit == commit) {
            bool complete = !have->second.files.empty();
            for (const std::string& rel : have->second.files) {
                if (!fs::exists(root / rel, ec)) { complete = false; }
            }
            if (complete) {
                std::cout << name << " is already installed at " << commit << " — nothing to do"
                          << std::endl;
                return 0;
            }
        }
        srcDir = cacheRoot() / "venv_tools" / name / commit;
        if (!gitFetch(gitUrl, ref, commit, srcDir, err)) { return fail(err); }
    } else if (!kontorUrl.empty()) {
        // F68-60…65.  The digest is only known once the bytes are here, so the
        // no-op of F68-57 comes after the fetch — it saves the build, which is
        // what costs.
        std::string base = kontorBase(kontorUrl);
        std::string err;
        std::string version = wantVersion;
        if (version.empty()) {
            std::vector<std::pair<std::string, std::string>> found;
            if (!kontorGraph(base, name, found, err)) { return fail(err); }
            version = found.front().second;
        }
        source = "kontor:" + base;
        if (!kontorFetch(base, name, version, srcDir, commit, err)) { return fail(err); }
        auto have = recs.find(name);
        if (have != recs.end() && have->second.commit == commit) {
            bool complete = !have->second.files.empty();
            for (const std::string& rel : have->second.files) {
                if (!fs::exists(root / rel, ec)) { complete = false; }
            }
            if (complete) {
                std::cout << name << " is already installed at " << commit << " — nothing to do"
                          << std::endl;
                return 0;
            }
        }
    } else {
        srcDir = fs::weakly_canonical(fs::absolute(localPath), ec);
        if (ec || !fs::is_directory(srcDir, ec)) {
            return fail("--path " + localPath + ": not a directory");
        }
        // No commit: a working tree is not a version, so this install is
        // rebuilt every time and `list` says it cannot be reproduced.
        source = "path:" + srcDir.string();
    }

    Manifest man;
    std::string err;
    if (!venv::readManifest(srcDir, man, err)) { return fail(err); }
    if (man.name != name) {
        return fail("aiml.tool.json in " + srcDir.string() + " is for '" + man.name +
                    "', not '" + name + "'");
    }
    if (name == "aiml") {
        return fail("aiml is the venv's own compiler — `aiml venv update` replaces it (spec/68 §10)");
    }
    if (!configsUseVenv(srcDir, err)) { return fail(err); }
    if (man.programs.empty() && man.libraries.empty() && man.package.empty() && man.files.empty()) {
        return fail("aiml.tool.json in " + srcDir.string() +
                    " declares neither programs, libraries, files nor a package — nothing to install");
    }

    // F68-53: built by the compiler it will live next to.  `files` alone build
    // only when `configs` names what makes them (F68-54a): static data needs no build.
    if (!man.programs.empty() || !man.libraries.empty() || (!man.files.empty() && !man.configs.empty())) {
        // §7: the venv's own `aiml build`, as a child of the target venv's
        // compiler — no exodus, no Python (F68-53).
        std::string aimlBin = (root / "bin" / "aiml").string();
        const char* const oldPath = std::getenv("PATH");
        std::vector<std::string> env = {
            "AIML_VENV=" + root.string(),
            "AIML=" + (root / "bin" / "aiml").string(),
            "PATH=" + (root / "bin").string() + (oldPath != nullptr && *oldPath != 0 ? ":" + std::string(oldPath) : ""),
        };
        std::cout << "building " << name << " in " << srcDir.string() << std::endl;
        // Either the whole project, or exactly the configurations the manifest
        // names — a repository whose `--all` also builds its tests and its wasm
        // targets would never install (F68-53).
        std::vector<std::vector<std::string>> builds;
        if (man.configs.empty()) {
            builds.push_back({aimlBin, "build", "--all"});
        } else {
            for (const std::string& cfg : man.configs) {
                if (!fs::is_regular_file(srcDir / cfg, ec)) {
                    return fail("aiml.tool.json names the configuration '" + cfg +
                                "', but " + (srcDir / cfg).string() + " is not there");
                }
                builds.push_back({aimlBin, "build", "-c", cfg});
            }
        }
        for (const auto& cmd : builds) {
            const int32_t rc = runProg(cmd, srcDir, env, nullptr);
            if (rc == 127) {
                return fail("cannot run " + aimlBin + " build (F68-53)");
            }
            if (rc != 0) {
                std::string what = man.configs.empty() ? std::string("--all") : cmd.back();
                return fail("building " + name + " (" + what + ") failed (exit " +
                            std::to_string(rc) + ")");
            }
        }
    }

    // From here to the end the venv is this command's alone (F68-201); the build above only used it.
    const VenvChange change(root, "aiml venv install " + name);
    if (!change.ok()) { return fail(change.why()); }
    recs = readRecords(recAt);                               // another install may have ended meanwhile

    // Collect what will be placed before touching the venv, so a missing
    // build output is found before the old copy is gone.
    std::vector<std::pair<fs::path, fs::path>> copies;   // from → to
    std::vector<std::string> placed;
    for (const std::string& rel : man.programs) {
        fs::path from = srcDir / rel;
        if (!fs::is_regular_file(from, ec)) {
            return fail("aiml.tool.json names the program '" + rel + "', but the build left no " +
                        from.string());
        }
        copies.emplace_back(from, root / "bin" / from.filename());
        placed.push_back("bin/" + from.filename().string());
    }
    for (const std::string& rel : man.libraries) {
        fs::path from = srcDir / rel;
        if (!fs::is_regular_file(from, ec)) {
            return fail("aiml.tool.json names the library '" + rel + "', but the build left no " +
                        from.string());
        }
        copies.emplace_back(from, root / "lib" / from.filename());
        placed.push_back("lib/" + from.filename().string());
    }
    fs::path pkgFrom;
    if (!man.package.empty()) {
        pkgFrom = (srcDir / man.package).lexically_normal();
        if (!fs::is_directory(pkgFrom, ec)) {
            return fail("aiml.tool.json names the package directory '" + man.package +
                        "', but there is no " + pkgFrom.string());
        }
        placed.push_back("lib/aiml/" + name);
    }

    // F68-58a: what a placed program or library loads from the build cache comes
    // along into lib/, under the name the loader asks for.
    {
        // The build above ran with this venv's aiml, so its cache is the venv's (F68-2).
        fs::path cache = fs::weakly_canonical(root / "__exodus_cache", ec);
        std::map<std::string, fs::path> wanted;   // SONAME → real file
        bool askedLdd = false;
        bool haveLdd = true;
        auto never = [](const std::string& so) {
            static const std::array<const char*, 9> kSystem = {"libc.so", "libm.so", "libpthread.so", "libdl.so",
                                                  "librt.so", "ld-linux", "linux-vdso", "libresolv.so",
                                                  "libutil.so"};
            for (const char* s : kSystem) {
                if (so.rfind(s, 0) == 0) { return true; }
            }
            return false;
        };
        if (fs::is_directory(cache, ec)) {
            for (const auto& cp : copies) {
                std::string out;
                askedLdd = true;
                const int32_t rc = runProg({"ldd", cp.first.string()}, {}, {}, &out);
                if (rc == 127) { haveLdd = false; break; }
                std::istringstream lines(out);
                std::string line;
                while (std::getline(lines, line)) {
                    // Only "so => /abs/path (addr)" lines that resolve into the cache count.
                    const size_t arrow = line.find(" => ");
                    std::string so;
                    std::string path;
                    if (arrow != std::string::npos) {
                        so = line.substr(0, arrow);
                        so.erase(0, so.find_first_not_of(" \t"));
                        const std::string rest = line.substr(arrow + 4);
                        const size_t paren = rest.find(" (");
                        path = paren == std::string::npos ? rest : rest.substr(0, paren);
                    }
                    const bool candidate = !path.empty() && path[0] == '/' && !never(so);
                    fs::path real;
                    if (candidate) { real = fs::weakly_canonical(path, ec); }
                    const fs::path rel = (candidate && !ec) ? real.lexically_relative(cache) : fs::path();
                    if (!rel.empty() && *rel.begin() != "..") { wanted.emplace(so, real); }
                }
            }
        }
        if (askedLdd && !haveLdd) {
            std::cout << "  no ldd: libraries from the build cache are not placed into the venv "
                         "(spec/68 F68-58a)" << std::endl;
        }
        for (const auto& w : wanted) {
            fs::path to = root / "lib" / w.first;
            std::string rel = "lib/" + w.first;
            if (fs::exists(to, ec)) {
                std::string owner;
                for (const auto& r : recs) {
                    if (r.first != name &&
                        std::find(r.second.files.begin(), r.second.files.end(), rel) != r.second.files.end()) {
                        owner = r.first;
                    }
                }
                bool mine = false;
                auto me = recs.find(name);
                if (me != recs.end()) {
                    mine = std::find(me->second.files.begin(), me->second.files.end(), rel) != me->second.files.end();
                }
                bool foreign_bytes = false;
                if (!mine) { foreign_bytes = sha256File(to.string()) != sha256File(w.second.string()); }
                if (foreign_bytes) {
                    if (!owner.empty()) {
                        return fail(rel + " was placed by '" + owner + "' with other bytes than " + name +
                                    " needs from " + w.second.string() + " (spec/68 F68-58a)");
                    }
                    return fail(rel + " is in the venv already, with other bytes than " + name +
                                " needs from " + w.second.string() + " (spec/68 F68-58a)");
                }
                if (!mine && owner.empty()) { continue; }   // the venv's own file: left alone, not ours
            }
            copies.emplace_back(w.second, to);
            placed.push_back(rel);
        }
        if (!wanted.empty()) {
            std::cout << "  " << wanted.size() << " librar" << (wanted.size() == 1 ? "y" : "ies")
                      << " from the build cache into lib/ (spec/68 F68-58a)" << std::endl;
        }
    }

    // F68-54a: the other files.  Checked as a whole before anything is placed.  A file the
    // venv has already is never overwritten: it stays, and other bytes get a warning.
    std::vector<std::pair<fs::path, fs::path>> fileCopies;   // from → to
    {
        std::vector<detail::FileEntry> entries;
        if (!venv::resolveFiles(srcDir, man, entries, err)) { return fail(err); }
        const auto me = recs.find(name);
        for (const detail::FileEntry& f : entries) {
            if (std::find(placed.begin(), placed.end(), f.rel) != placed.end()) {
                return fail("aiml.tool.json places two files at " + f.rel + " (spec/68 F68-54a)");
            }
            const fs::path to = root / f.rel;
            const bool mine = me != recs.end() &&
                std::find(me->second.files.begin(), me->second.files.end(), f.rel) != me->second.files.end();
            std::string owner;
            for (const auto& r : recs) {
                if (r.first != name &&
                    std::find(r.second.files.begin(), r.second.files.end(), f.rel) != r.second.files.end()) {
                    owner = r.first;
                }
            }
            const bool there = fs::exists(to, ec) || fs::is_symlink(to, ec);
            if (there && (!mine || !owner.empty())) {
                const bool same = fs::is_regular_file(to, ec) &&
                                  sha256File(to.string()) == sha256File(f.from.string());
                if (!same) {
                    std::cerr << "aiml venv: warning: " << f.rel << " is in the venv already"
                              << (owner.empty() ? std::string() : " (placed by '" + owner + "')")
                              << " with other contents — it stays, " << name << " does not get its own "
                                 "(spec/68 F68-54a)" << std::endl;
                } else if (!owner.empty()) {
                    placed.push_back(f.rel);                 // shared: it goes with the last of them
                }
                continue;
            }
            // A directory of this name, or a file where a directory is needed, cannot be placed over.
            for (fs::path dir = to.parent_path(); dir != root && dir.string().size() > root.string().size();
                 dir = dir.parent_path()) {
                if (fs::exists(dir, ec) && !fs::is_directory(dir, ec)) {
                    return fail("aiml.tool.json: " + f.rel + " needs the directory " + dir.string() +
                                ", which is a file (spec/68 F68-54a)");
                }
            }
            fileCopies.emplace_back(f.from, to);
            placed.push_back(f.rel);
        }
    }
    // F68-190: the declared services stay in the venv, for `aiml venv service`.
    if (!man.services.empty()) {
        placed.push_back(fs::relative(serviceFile(root, name), root, ec).generic_string());
    }

    // The old copy goes only now, after the build worked (F68-57).
    auto old = recs.find(name);
    if (old != recs.end()) { dropFiles(root, old->second, recs, name); }

    using fs::perms;
    const perms exec = perms::owner_all | perms::group_read | perms::group_exec
                     | perms::others_read | perms::others_exec;
    const perms data = perms::owner_read | perms::owner_write | perms::group_read | perms::others_read;
    for (const auto& cp : copies) {
        const bool isProgram = cp.second.parent_path().filename() == "bin";
        if (!installFile(cp.first, cp.second, isProgram ? exec : data, err)) { return fail(err); }
        // F68-55: checked, not patched.
        if (!runpathOk(cp.second)) {
            std::cerr << "aiml venv: warning: " << cp.second.filename().string()
                      << " has no $ORIGIN-relative RUNPATH — it will only run where its build "
                         "tree is (spec/68 F68-23)" << std::endl;
        }
    }
    for (const auto& cp : fileCopies) {
        fs::create_directories(cp.second.parent_path(), ec);
        const bool runnable = (fs::status(cp.first, ec).permissions() & perms::owner_exec) != perms::none;
        if (!installFile(cp.first, cp.second, runnable ? exec : data, err)) { return fail(err); }
    }
    if (!man.services.empty()) {
        const fs::path at = serviceFile(root, name);
        fs::create_directories(at.parent_path(), ec);
        if (!writeText(at, man.services + "\n", err)) { return fail(err); }
    }
    if (!pkgFrom.empty()) {
        fs::path pkgTo = root / "lib" / "aiml" / name;
        std::vector<fs::path> outputs;
        for (const auto& cp : copies) { outputs.push_back(cp.first); }
        fs::remove_all(pkgTo, ec);
        if (!copyPackage(pkgFrom, pkgTo, outputs, err)) { return fail(err); }
        Table table = readTable(tableFile(root));
        table[name]["path"] = name;                       // relative to lib/aiml (F68-32)
        if (!man.version.empty()) { table[name]["version"] = man.version; }
        if (!writeTable(tableFile(root), table, err)) { return fail(err); }
    }

    Record rec;
    rec.source = source;
    rec.commit = commit;
    rec.version = man.version;
    rec.files = placed;
    recs[name] = rec;
    if (!writeRecords(recAt, recs, err)) { return fail(err); }

    std::cout << "installed " << name;
    if (!man.version.empty()) { std::cout << " " << man.version; }
    std::cout << " into " << root.string() << " (" << placed.size() << " entries)" << std::endl;
    if (!man.services.empty()) {
        std::cout << "  it declares services: aiml venv service install " << name << std::endl;
    }
    return 0;
}

// ── §6.3: publishing a tool to kontor ─────────────────────────────────────
//
// The counterpart of `install --kontor`: what `install` fetches from
// /exodus/<name>/<version>/ is put there by `publish`, in the shape install
// expects (F68-62) — so a tool goes from one venv into kontor and out into the
// next without a script in between.

// A field of a JSON manifest, "" when it is missing or no scalar.
std::string jsonField(const fs::path& file, const char* key) {
    try {
        YAML::Node doc = YAML::LoadFile(file.string());
        if (doc[key]) {
            if (doc[key].IsScalar()) { return doc[key].as<std::string>(); }
        }
    } catch (const std::exception&) {}
    return "";
}

// The `message` kontor puts in a JSON error, else the body as it came.
std::string kontorMessage(const std::string& body) {
    try {
        const YAML::Node doc = YAML::Load(body);
        if (doc.IsMap() && doc["error"]) {
            if (doc["error"].IsScalar()) { return doc["error"].as<std::string>(); }
        }
        if (doc.IsMap() && doc["message"]) {
            if (doc["message"].IsScalar()) { return doc["message"].as<std::string>(); }
        }
    } catch (const std::exception&) {}
    return body.size() > 200 ? body.substr(0, 200) + "…" : body;
}

// F68-72: what git tracks, in the working tree's state, as <stage>/<dir>/.
bool stageTracked(const fs::path& repo, const fs::path& stage, std::vector<std::string>& files,
                  std::string& err) {
    std::string out;
    const int32_t rc = runProg({"git", "-C", repo.string(), "ls-files", "-z"}, {}, {}, &out);
    if (rc == 127) { err = "git is not on PATH (F68-51)"; return false; }
    if (rc != 0) {
        err = repo.string() + " is no git checkout — publish packs what git tracks (F68-72)";
        return false;
    }
    std::error_code ec;
    size_t at = 0;
    while (at < out.size()) {
        size_t end = out.find('\0', at);
        if (end == std::string::npos) { end = out.size(); }
        std::string rel = out.substr(at, end - at);
        at = end + 1;
        const fs::path from = repo / rel;
        const fs::path to = stage / rel;
        // An empty entry names nothing; a missing one is deleted in the tree, not yet in git.
        const fs::file_status st = rel.empty() ? fs::file_status() : fs::symlink_status(from, ec);
        // Anything else that exists is a submodule: not ours to pack.
        if (fs::is_symlink(st) || fs::is_regular_file(st)) {
            fs::create_directories(to.parent_path(), ec);
            if (fs::is_symlink(st)) { fs::copy_symlink(from, to, ec); }
            else { fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec); }
            if (ec) { err = "cannot stage " + rel + ": " + ec.message(); return false; }
            files.push_back(rel);
        }
    }
    return true;
}

int32_t cmdPublish(const std::string& wantName, const std::string& pathArg, const std::string& kontorUrl,
               bool overwrite) {
    if (kontorUrl.empty()) { return fail("publish needs a target: --kontor <url> (spec/68 §6.3)"); }
    if (kontorToken().empty()) {
        return fail("publish needs $KONTOR_TOKEN, a kontor token with the role writer (F68-74)");
    }

    std::error_code ec;
    fs::path repo = fs::weakly_canonical(fs::absolute(pathArg.empty() ? "." : pathArg), ec);
    if (ec || !fs::is_directory(repo, ec)) { return fail("--path " + pathArg + ": no such directory"); }

    // F68-70: aiml.tool.json says what the tool is, as it does for install.
    Manifest man;
    std::string err;
    if (!venv::readManifest(repo, man, err)) { return fail(err); }
    if (man.name.empty() || man.version.empty()) {
        return fail((repo / "aiml.tool.json").string() + " must name both name and version to be published");
    }
    if (!wantName.empty() && wantName != man.name) {
        return fail("aiml.tool.json names '" + man.name + "', not '" + wantName + "'");
    }

    // F68-71: the manifest kontor keeps — exodus.json where there is one, and
    // it must say the same name and version as aiml.tool.json.
    fs::path manifest = repo / "exodus.json";
    if (fs::is_regular_file(manifest, ec)) {
        std::string en = jsonField(manifest, "name");
        std::string ev = jsonField(manifest, "version");
        if (en != man.name || ev != man.version) {
            return fail("exodus.json says " + en + "@" + ev + ", aiml.tool.json says " +
                        man.name + "@" + man.version + " — one version, one name");
        }
    } else {
        manifest = repo / "aiml.tool.json";
    }

    // F68-72: a committed state.  A version is published once (F68-73), so
    // what goes out has to be something that can be named afterwards.
    std::string dirty;
    int32_t rc = runProg({"git", "-C", repo.string(), "status", "--porcelain", "--untracked-files=no"},
                     {}, {}, &dirty);
    if (rc == 127) { return fail("git is not on PATH (F68-51)"); }
    if (rc != 0) { return fail(repo.string() + " is no git checkout — publish packs what git tracks (F68-72)"); }
    if (!dirty.empty()) {
        return fail(repo.string() + " has uncommitted changes — commit them first, a published "
                    "version cannot be replaced (F68-72/73)");
    }

    std::string base = kontorBase(kontorUrl);
    std::string prefix = base + "/exodus/" + man.name + "/" + man.version;
    std::string dirName = man.name + "-" + man.version;
    fs::path work = cacheRoot() / "venv_publish" / dirName;
    fs::remove_all(work, ec);
    fs::create_directories(work / "stage" / dirName, ec);
    if (ec) { return fail("cannot make " + work.string() + ": " + ec.message()); }

    // F68-73: a version that kontor has is not overwritten — asked before
    // anything is sent, so an older kontor that would overwrite never gets the chance.
    // F68-76: --overwrite asks too, and then leaves the verdict to kontor, which
    // lets only a token with the admin right replace (kontor FW-47a).
    int32_t status = 0;
    std::string answer;
    if (!httpCall("GET", prefix + "/package", {}, work / "existing", status, answer, err)) {
        return fail(err);
    }
    fs::remove(work / "existing", ec);
    if (status == 200 && !overwrite) {
        return fail(man.name + "@" + man.version + " is already in kontor at " + base +
                    " — a published version is not replaced; raise \"version\" in aiml.tool.json (F68-73)");
    }
    if (status == 410 && !overwrite) {
        return fail(man.name + "@" + man.version + " was deleted in kontor at " + base +
                    " — a deleted version number is not reused; raise \"version\" in aiml.tool.json (F68-73)");
    }
    if (status == 401 || status == 403) {
        return fail(prefix + "/package: HTTP " + std::to_string(status) + " — " + kontorMessage(answer));
    }
    if (status != 404 && !(overwrite && (status == 200 || status == 410))) {
        return fail(prefix + "/package: HTTP " + std::to_string(status));
    }
    const bool replacing = status == 200 || status == 410;

    std::vector<std::string> files;
    if (!stageTracked(repo, work / "stage" / dirName, files, err)) { return fail(err); }
    for (const fs::path& need : {fs::path("aiml.tool.json"), manifest.filename()}) {
        if (!fs::exists(work / "stage" / dirName / need, ec)) {
            return fail(need.string() + " is in " + repo.string() + " but not in git — 'git add " +
                        need.string() + "' (F68-72)");
        }
    }

    // F68-72: reproducible bytes — sorted, mtime 0, owner 0:0, gzip without a
    // name or a time.  The same commit gives the same digest on every machine.
    fs::path tarFile = work / "package.tar";
    rc = runProg({"tar", "--sort=name", "--mtime=@0", "--owner=0", "--group=0", "--numeric-owner",
                  "--mode=u+rwX,go+rX,go-w", "-C", (work / "stage").string(), "-cf",
                  tarFile.string(), dirName}, {}, {}, nullptr);
    if (rc == 127) { return fail("tar is not on PATH (F68-72)"); }
    if (rc != 0) { return fail("tar failed (exit " + std::to_string(rc) + ")"); }
    rc = runProg({"gzip", "-n", "-9", "-f", tarFile.string()}, {}, {}, nullptr);
    if (rc == 127) { return fail("gzip is not on PATH (F68-72)"); }
    if (rc != 0) { return fail("gzip failed (exit " + std::to_string(rc) + ")"); }
    fs::path archive = work / "package.tar.gz";
    char* const hex = aiml_sha256_file(archive.string().c_str());
    std::string digest = hex != nullptr && *hex != 0 ? std::string("sha256:") + hex : std::string();
    const uintmax_t size = fs::file_size(archive, ec);

    // F68-71: manifest first — kontor takes no package without one.
    struct Put { std::string what; fs::path file; std::string url; };
    const std::array<Put, 2> puts = {Put{"manifest", manifest, prefix + "/exodus.json"},
                                     Put{"package", archive, prefix + "/package"}};
    for (const Put& put : puts) {
        if (!httpCall("PUT", put.url, put.file, {}, status, answer, err)) { return fail(err); }
        if (status == 409) {
            return fail(put.url + ": HTTP 409 — " + kontorMessage(answer) +
                        (overwrite ? " (F68-76: only a token with the admin right overwrites)" : " (F68-73)"));
        }
        if (status != 200 && status != 201) {
            return fail(put.url + ": HTTP " + std::to_string(status) + " — " + kontorMessage(answer));
        }
    }
    fs::remove_all(work / "stage", ec);
    std::cout << (replacing ? "replaced " : "published ") << man.name << " " << man.version << " (" << files.size()
              << " files, " << size << " bytes, " << digest << ") → " << prefix << "\n"
              << "  install it with: aiml venv install " << man.name << " --kontor " << base
              << " --version " << man.version << std::endl;
    return 0;
}


// ── §9: asset packages ────────────────────────────────────────────────────
//
// One root, <venv>/assets, one directory per package (F68-121).  The rules of
// F68-122…124 are checked on the tree before it is published and on the
// unpacked archive before it is placed, so a package that a compile would
// lose files of, or trip over, never gets into kontor or into a venv.

fs::path assetDir(const fs::path& root) { return root / "assets"; }
fs::path assetRecordFile(const fs::path& root) { return root / "lib" / "aiml" / "aiml.assets.json"; }

struct AssetRecord {
    std::string source;
    std::string version;
    std::string digest;
};
using AssetRecords = std::map<std::string, AssetRecord>;

AssetRecords readAssetRecords(const fs::path& file) {
    AssetRecords r;
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) { return r; }
    try {
        YAML::Node doc = YAML::LoadFile(file.string());
        YAML::Node assets = doc["assets"];
        if (!assets || !assets.IsMap()) { return r; }
        for (const auto& kv : assets) {
            AssetRecord rec;
            const YAML::Node& v = kv.second;
            if (v["source"]) { rec.source = v["source"].as<std::string>(); }
            if (v["version"]) { rec.version = v["version"].as<std::string>(); }
            if (v["digest"]) { rec.digest = v["digest"].as<std::string>(); }
            r[kv.first.as<std::string>()] = rec;
        }
    } catch (const std::exception&) {}
    return r;
}

bool writeAssetRecords(const fs::path& file, const AssetRecords& r, std::string& err) {
    std::ostringstream ss;
    ss << "{\"assets\": {";
    bool first = true;
    for (const auto& kv : r) {
        ss << (first ? "\n  " : ",\n  ") << "\"" << jsonEscape(kv.first) << "\": {"
           << "\"source\": \"" << jsonEscape(kv.second.source) << "\", "
           << "\"version\": \"" << jsonEscape(kv.second.version) << "\", "
           << "\"digest\": \"" << jsonEscape(kv.second.digest) << "\"}";
        first = false;
    }
    ss << (first ? "}}\n" : "\n}}\n");
    return writeText(file, ss.str(), err);
}

// F68-122: [a-z0-9]+(_[a-z0-9]+)* — words of lowercase letters and digits,
// joined by single underscores.
bool snakeWord(const std::string& s) {
    if (s.empty() || s.front() == '_' || s.back() == '_') { return false; }
    char prev = 0;
    for (char c : s) {
        const bool word = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!word && c != '_') { return false; }
        if (c == '_' && prev == '_') { return false; }
        prev = c;
    }
    return true;
}

bool assetPackageName(const std::string& s) { return !s.empty() && s[0] >= 'a' && s[0] <= 'z' && snakeWord(s); }

bool assetVersion(const std::string& s) {
    bool ret_val{};
    bool ret_found = false;
    if (s.empty() || aiml::ascii_isalnum(static_cast<unsigned char>(s[0])) == 0) {
        ret_val = false;
    } else {
        for (char c : s) {
            if (aiml::ascii_isalnum(static_cast<unsigned char>(c)) == 0 && c != '.' && c != '+' && c != '_' && c != '-') {
                ret_val = false;
                ret_found = true;
                break;
            }
        }
        if (!ret_found) {
            ret_val = true;
        }
    }
    return ret_val;
}

// (kind, stem) → the path it was found at, relative to its package.
using AssetIndex = std::map<std::pair<int, std::string>, std::string>;

// Walk one package tree.  `problems` gets one line per violation of
// F68-122…124; `index` every asset file by (kind, stem).  `inArchive`: the
// tree was unpacked from an archive, so a second name of one file is a hard
// link the archive carried (a working tree may well have hard links elsewhere).
void checkAssetTree(const fs::path& tree, bool inArchive, AssetIndex& index,
                    std::vector<std::string>& problems) {
    std::error_code ec;
    size_t files = 0;
    auto it = fs::recursive_directory_iterator(tree, fs::directory_options::none, ec);
    if (ec) { problems.push_back(tree.string() + ": " + ec.message()); return; }
    for (; it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { problems.push_back(tree.string() + ": " + ec.message()); return; }
        const fs::path p = it->path();
        const std::string rel = p.lexically_relative(tree).generic_string();
        const std::string leaf = p.filename().string();
        fs::file_status st = fs::symlink_status(p, ec);
        if (fs::is_symlink(st)) {
            problems.push_back(rel + ": a symbolic link — a package holds files and directories only (F68-124)");
            continue;
        }
        if (fs::is_directory(st)) {
            if (!snakeWord(leaf)) {
                problems.push_back(rel + "/: the directory name '" + leaf + "' is no snake_case (F68-122)");
            }
            continue;
        }
        if (!fs::is_regular_file(st)) {
            problems.push_back(rel + ": neither a file nor a directory (F68-124)");
            continue;
        }
        ++files;
        if (inArchive && fs::hard_link_count(p, ec) > 1) {
            problems.push_back(rel + ": a hard link — one file, one name (F68-124)");
            continue;
        }
        const size_t dot = leaf.find('.');
        if (dot == std::string::npos || leaf.find('.', dot + 1) != std::string::npos) {
            problems.push_back(rel + ": a file is <stem>.<ext> with exactly one dot (F68-122)");
            continue;
        }
        std::string stem = leaf.substr(0, dot);
        std::string ext = leaf.substr(dot + 1);
        const AIML::AssetKind kind = AIML::AssetScanner::classify(leaf);
        const bool lowerExt = std::none_of(ext.begin(), ext.end(), [](char c) { return aiml::ascii_isupper(static_cast<unsigned char>(c)); });
        if (kind == AIML::AssetKind::Unknown) {
            problems.push_back(rel + ": '." + ext + "' is no asset kind of spec/44_7 (F68-124)");
            continue;
        }
        if (!lowerExt) {
            problems.push_back(rel + ": the extension is spelled in lowercase (F68-122)");
            continue;
        }
        if (!snakeWord(stem)) {
            problems.push_back(rel + ": the name '" + stem + "' is no snake_case (F68-122)");
            continue;
        }
        auto key = std::make_pair(static_cast<int>(kind), stem);
        auto hit = index.find(key);
        if (hit != index.end()) {
            problems.push_back(rel + ": the " + std::string(AIML::AssetScanner::kind_name(kind)) + " '" + stem +
                               "' is there already as " + hit->second + " — a stem is unique per kind (F68-123)");
            continue;
        }
        index.emplace(key, rel);
    }
    if (files == 0) { problems.push_back(tree.string() + ": the package holds no file (F68-124)"); }
}

int32_t reportProblems(const std::string& what, const std::vector<std::string>& problems) {
    for (const std::string& p : problems) { std::cerr << "  " << p << std::endl; }
    return fail(what + ": " + std::to_string(problems.size()) + " problem" +
                (problems.size() == 1 ? "" : "s") + " — nothing done (spec/68 §9)");
}

size_t countFiles(const fs::path& dir) {
    size_t n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec)) { ++n; }
    }
    return n;
}

// F68-125
int32_t cmdAssetPublish(const fs::path& root, const std::string& name, const std::string& version,
                    const std::string& pathArg, const std::string& kontorUrl, bool overwrite) {
    if (name.empty() || version.empty() || pathArg.empty() || kontorUrl.empty()) { return usage(); }
    if (!assetPackageName(name)) {
        return fail("'" + name + "' is no asset package name: [a-z][a-z0-9]*(_[a-z0-9]+)* (F68-122)");
    }
    if (!assetVersion(version)) { return fail("'" + version + "' is no version (F68-122)"); }
    if (kontorToken().empty()) {
        return fail("asset publish needs $KONTOR_TOKEN, a kontor token with the role writer (F68-125)");
    }
    std::error_code ec;
    fs::path dir = fs::weakly_canonical(fs::absolute(pathArg), ec);
    if (ec || !fs::is_directory(dir, ec)) { return fail("--path " + pathArg + ": no such directory"); }

    AssetIndex index;
    std::vector<std::string> problems;
    checkAssetTree(dir, false, index, problems);
    if (!problems.empty()) { return reportProblems("asset publish " + name + " " + version, problems); }

    std::string base = kontorBase(kontorUrl);
    std::string url = base + "/generic/" + name + "/" + version + "/" + name + ".tar.gz";
    fs::path work = cacheRoot() / "venv_publish_assets" / (name + "-" + version);
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);
    if (ec) { return fail("cannot make " + work.string() + ": " + ec.message()); }

    int32_t status = 0;
    std::string answer;
    std::string err;
    if (!httpCall("GET", url, {}, work / "existing", status, answer, err)) { return fail(err); }
    fs::remove(work / "existing", ec);
    if (status == 200 && !overwrite) {
        return fail(name + " " + version + " is already in kontor at " + base +
                    " — a published version is not replaced; raise the version, or --overwrite (F68-125)");
    }
    if (status == 401 || status == 403) {
        return fail(url + ": HTTP " + std::to_string(status) + " — " + kontorMessage(answer));
    }
    if (status != 404 && status != 200) { return fail(url + ": HTTP " + std::to_string(status)); }
    const bool replacing = status == 200;

    // F68-125/F68-72: reproducible — sorted, mtime 0, owner 0:0, gzip -n; the
    // root is the directory's content (F68-120).
    std::vector<std::string> top;
    for (const auto& ent : fs::directory_iterator(dir, ec)) { top.push_back(ent.path().filename().string()); }
    std::sort(top.begin(), top.end());
    fs::path tarFile = work / (name + ".tar");
    std::vector<std::string> cmd = {"tar", "--sort=name", "--mtime=@0", "--owner=0", "--group=0",
                                    "--numeric-owner", "--hard-dereference", "--mode=u+rw,go+r,go-w,a-s",
                                    "-C", dir.string(), "-cf", tarFile.string()};
    cmd.insert(cmd.end(), top.begin(), top.end());
    int32_t rc = runProg(cmd, {}, {}, nullptr);
    if (rc == 127) { return fail("tar is not on PATH (F68-125)"); }
    if (rc != 0) { return fail("tar failed (exit " + std::to_string(rc) + ")"); }
    rc = runProg({"gzip", "-n", "-9", "-f", tarFile.string()}, {}, {}, nullptr);
    if (rc == 127) { return fail("gzip is not on PATH (F68-125)"); }
    if (rc != 0) { return fail("gzip failed (exit " + std::to_string(rc) + ")"); }
    fs::path archive = work / (name + ".tar.gz");
    std::string hex = sha256File(archive.string());
    if (hex.empty()) { return fail("cannot read back " + archive.string()); }
    const uintmax_t size = fs::file_size(archive, ec);

    if (!httpCall("PUT", url, archive, {}, status, answer, err, {{"X-Checksum-Sha256", hex}})) { return fail(err); }
    if (status != 200 && status != 201) {
        return fail(url + ": HTTP " + std::to_string(status) + " — " + kontorMessage(answer));
    }
    std::cout << (replacing ? "replaced " : "published ") << name << " " << version << " (" << index.size()
              << " files, " << size << " bytes, sha256:" << hex << ") → " << url << "\n"
              << "  install it with: aiml venv asset install " << name << " --kontor " << base
              << " --version " << version << std::endl;
    return 0;
}

// F68-126
int32_t cmdAssetInstall(const fs::path& root, const std::string& name, const std::string& kontorUrl,
                    const std::string& version, const std::string& pathArg) {
    if (name.empty() || kontorUrl.empty() == pathArg.empty()) { return usage(); }
    if (!kontorUrl.empty() && version.empty()) {
        return fail("asset install --kontor needs --version <v> — an asset package has no latest (F68-129)");
    }
    if (!assetPackageName(name)) {
        return fail("'" + name + "' is no asset package name: [a-z][a-z0-9]*(_[a-z0-9]+)* (F68-122)");
    }
    if (!version.empty() && !assetVersion(version)) { return fail("'" + version + "' is no version (F68-122)"); }
    std::error_code ec;
    std::string err;
    std::string source;
    fs::path archive;
    fs::path at = cacheRoot() / "venv_assets" / name / (version.empty() ? std::string("_path") : version);
    fs::create_directories(at, ec);
    if (ec) { return fail("cannot make " + at.string() + ": " + ec.message()); }
    if (!kontorUrl.empty()) {
        std::string base = kontorBase(kontorUrl);
        archive = at / (name + ".tar.gz");
        std::string body;
        if (!httpGet(base + "/generic/" + name + "/" + version + "/" + name + ".tar.gz", archive, body, err)) {
            fs::remove(archive, ec);
            return fail(err);
        }
        source = "kontor:" + base;
    } else {
        archive = fs::weakly_canonical(fs::absolute(pathArg), ec);
        if (ec || !fs::is_regular_file(archive, ec)) { return fail("--path " + pathArg + ": no such file"); }
        source = "path:" + archive.string();
    }
    std::string hex = sha256File(archive.string());
    if (hex.empty()) { return fail("cannot read " + archive.string()); }
    std::string digest = "sha256:" + hex;

    fs::path recAt = assetRecordFile(root);
    AssetRecords recs = readAssetRecords(recAt);
    fs::path target = assetDir(root) / name;
    auto old = recs.find(name);
    if (old != recs.end() && old->second.digest == digest && fs::is_directory(target, ec)) {
        std::cout << name << " " << (old->second.version.empty() ? "" : old->second.version + " ")
                  << "is installed already (" << digest << ")" << std::endl;
        return 0;
    }

    // Unpacked and checked in the cache (F68-52), placed only when it passed.
    fs::path stage = at / ("_stage." + std::to_string(getpid()));
    fs::remove_all(stage, ec);
    fs::create_directories(stage, ec);
    auto cleanup = [&]() { std::error_code e; fs::remove_all(stage, e); };
    const int32_t urc = aiml_compress_untar(archive.string().c_str(), stage.string().c_str());
    if (urc != 0) {
        cleanup();
        return fail(archive.string() + ": not a readable tar.gz, or an entry outside the package "
                    "(compress.untar " + std::to_string(urc) + ", F68-124)");
    }
    AssetIndex index;
    std::vector<std::string> problems;
    checkAssetTree(stage, true, index, problems);
    if (!problems.empty()) {
        cleanup();
        return reportProblems("asset install " + name, problems);
    }

    // Into the venv beside the root (not under assets/, where a compile would
    // see it), then renamed into place; the old tree goes after that.
    fs::path pid = std::to_string(getpid());
    // spec/68 F68-126a: `aiml venv create <dir>` makes lib/aiml/, but a venv unpacked from the release
    // tarball has none (it carries lib/aiml.version, lib/aiml-builtin/, lib/wasm32/, not lib/aiml/)
    // -- and that is how CI consumes the compiler.  Create it before staging into it, else the
    // fs::copy below fails with ENOENT on exactly the venv §9 exists for.
    fs::create_directories(root / "lib" / "aiml", ec);
    if (ec) { return fail("cannot create " + (root / "lib" / "aiml").string() + ": " + ec.message()); }
    fs::path incoming = root / "lib" / "aiml" / (".asset_new." + pid.string());
    fs::path outgoing = root / "lib" / "aiml" / (".asset_old." + pid.string());
    fs::remove_all(incoming, ec);
    fs::copy(stage, incoming, fs::copy_options::recursive, ec);
    cleanup();
    // Keep the copy's own error: the cleanup remove_all below would otherwise overwrite `ec`
    // (a successful remove sets it to 0) and the message would read "Success" for a failure.
    if (ec) { std::string why = ec.message(); std::error_code e2; fs::remove_all(incoming, e2);
              return fail("cannot copy the package into " + root.string() + ": " + why); }
    const VenvChange change(root, "aiml venv asset install " + name);
    if (!change.ok()) {
        std::error_code e2;
        fs::remove_all(incoming, e2);
        return fail(change.why());
    }
    recs = readAssetRecords(recAt);
    fs::create_directories(assetDir(root), ec);
    const bool hadOld = fs::exists(target, ec);
    if (hadOld) {
        fs::rename(target, outgoing, ec);
        if (ec) { fs::remove_all(incoming, ec); return fail("cannot move " + target.string() + " aside: " + ec.message()); }
    }
    fs::rename(incoming, target, ec);
    if (ec) {
        std::error_code e2;
        if (hadOld) { fs::rename(outgoing, target, e2); }
        fs::remove_all(incoming, e2);
        return fail("cannot place " + target.string() + ": " + ec.message());
    }
    fs::remove_all(outgoing, ec);
    recs[name] = AssetRecord{source, version, digest};
    if (!writeAssetRecords(recAt, recs, err)) { return fail(err); }
    std::cout << (hadOld ? "updated " : "installed ") << name << (version.empty() ? "" : " " + version)
              << " (" << index.size() << " files, " << digest << ") → " << target.string() << std::endl;
    return 0;
}

// F68-127
int32_t cmdAssetList(const fs::path& root) {
    AssetRecords recs = readAssetRecords(assetRecordFile(root));
    int32_t ret_val{};
    if (recs.empty()) {
        std::cout << "no asset packages installed in " << root.string() << std::endl;
        ret_val = 0;
    } else {
        for (const auto& kv : recs) {
            std::cout << kv.first;
            if (!kv.second.version.empty()) { std::cout << " " << kv.second.version; }
            std::cout << "  " << kv.second.source << " @ " << kv.second.digest << "  "
                      << countFiles(assetDir(root) / kv.first) << " file(s)" << std::endl;
        }
        ret_val = 0;
    }
    return ret_val;
}

int32_t cmdAssetRemove(const fs::path& root, const std::string& name) {
    const VenvChange change(root, "aiml venv asset remove " + name);
    if (!change.ok()) { return fail(change.why()); }
    fs::path recAt = assetRecordFile(root);
    AssetRecords recs = readAssetRecords(recAt);
    auto it = recs.find(name);
    std::error_code ec;
    int32_t ret_val{};
    if (it == recs.end()) {
        ret_val = fail("no asset package '" + name + "' in " + root.string());
    } else {
        fs::remove_all(assetDir(root) / name, ec);
        if (ec) {
            ret_val = fail("cannot remove " + (assetDir(root) / name).string() + ": " + ec.message());
        } else {
            recs.erase(it);
            std::string err;
            if (!writeAssetRecords(recAt, recs, err)) {
                ret_val = fail(err);
            } else {
                std::cout << "removed the asset package " << name << " from " << root.string() << std::endl;
                ret_val = 0;
            }
        }
    }
    return ret_val;
}


// ── §10: updating the venv's aiml ─────────────────────────────────────────

// F68-116: dot-separated non-negative integers, a leading v dropped; anything
// else is no version (a git-<sha> build, a tag of another kind).
bool parseVersion(const std::string& raw, std::vector<long>& out) {
    out.clear();
    std::string s = !raw.empty() && (raw[0] == 'v' || raw[0] == 'V') ? raw.substr(1) : raw;
    if (s.empty()) { return false; }
    size_t at = 0;
    while (at <= s.size()) {
        size_t end = s.find('.', at);
        if (end == std::string::npos) { end = s.size(); }
        std::string seg = s.substr(at, end - at);
        if (seg.empty() || seg.size() > 9 || !std::all_of(seg.begin(), seg.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return false;
        }
        out.push_back(std::stol(seg));
        at = end + 1;
    }
    return true;
}

int32_t cmpVersion(std::vector<long> a, std::vector<long> b) {   // a missing segment counts as 0
    const size_t n = std::max(a.size(), b.size());
    a.resize(n, 0);
    b.resize(n, 0);
    return a < b ? -1 : (a > b ? 1 : 0);
}

std::string firstLine(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::string ret_val = "";
    bool have_line = false;
    if (in) { have_line = static_cast<bool>(std::getline(in, line)); }
    if (have_line) {
        while (!line.empty() && aiml::ascii_isspace(static_cast<unsigned char>(line.back())) != 0) { line.pop_back(); }
        ret_val = std::move(line);
    }
    return ret_val;
}

fs::path releaseRecordFile(const fs::path& root) { return root / "lib" / "aiml" / "aiml.release.json"; }

struct GithubRelease {
    std::string tag;
    std::string archiveUrl;
    std::string sumUrl;
    std::vector<long> version;
};

// F68-130: the release listing, the only request that carries a GitHub token.
bool githubReleases(const std::string& repo, std::vector<GithubRelease>& out, std::string& err) {
    const char* const apiEnv = std::getenv("AIML_GITHUB_API");
    std::string api = apiEnv != nullptr && *apiEnv != 0 ? apiEnv : "https://api.github.com";
    while (!api.empty() && api.back() == '/') { api.pop_back(); }
    std::string url = api + "/repos/" + repo + "/releases";
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Accept", "application/vnd.github+json"}, {"User-Agent", "aiml-venv-update"}};
    const char* tok = std::getenv("GITHUB_TOKEN");
    if (tok == nullptr || *tok == 0) { tok = std::getenv("GH_TOKEN"); }
    if (tok != nullptr && *tok != 0) { headers.push_back({"Authorization", std::string("Bearer ") + tok}); }
    int32_t status = 0;
    std::string body;
    if (!httpCall("GET", url, {}, {}, status, body, err, headers, false)) { return false; }
    if (status != 200) {
        err = url + ": HTTP " + std::to_string(status) + " — " + kontorMessage(body);
        return false;
    }
    try {
        YAML::Node doc = YAML::Load(body);   // JSON is YAML
        if (!doc.IsSequence()) { err = url + ": no list of releases"; return false; }
        for (const auto& r : doc) {
            if (!r.IsMap() || !r["tag_name"]) { continue; }
            if (r["draft"] && r["draft"].IsScalar() && r["draft"].as<std::string>() == "true") { continue; }
            GithubRelease rel;
            rel.tag = r["tag_name"].as<std::string>();
            if (!parseVersion(rel.tag, rel.version)) { continue; }
            std::string want = "aiml-" + rel.tag + "-linux-x86_64.tar.gz";
            if (r["assets"] && r["assets"].IsSequence()) {
                for (const auto& a : r["assets"]) {
                    if (!a["name"] || !a["browser_download_url"]) { continue; }
                    std::string n = a["name"].as<std::string>();
                    if (n == want) { rel.archiveUrl = a["browser_download_url"].as<std::string>(); }
                    if (n == want + ".sha256") { rel.sumUrl = a["browser_download_url"].as<std::string>(); }
                }
            }
            out.push_back(rel);
        }
    } catch (const std::exception& e) {
        err = url + ": " + e.what();
        return false;
    }
    return true;
}

bool fetchTo(const std::string& url, const fs::path& file, std::string& err) {
    int32_t status = 0;
    std::string body;
    bool ret_val{};
    if (!httpCall("GET", url, {}, file, status, body, err, {{"User-Agent", "aiml-venv-update"}}, false)) {
        ret_val = false;
    } else {
        if (status != 200) {
            err = url + ": HTTP " + std::to_string(status);
            ret_val = false;
        } else {
            ret_val = true;
        }
    }
    return ret_val;
}

// ── §11: the venv as OCI layers in kontor (publish --oci, update --kontor) ──
//
// A release bundle is ~136 MB, and 58 of its 62 files — the bundled third-party
// libraries (LLVM, ICU, …) — do not change between two releases.  One tar.gz
// over everything is one blob, so kontor's content store found nothing to share
// and every release went up in full.  As an OCI image with two layers
//
//   libs   lib/lib*.so* that are not aiml's own (libaiml*.so)
//   aiml   everything else: bin/aiml, lib/libaiml.so, lib/wasm32/, built-ins, env
//
// the libraries are one blob that the next release finds in kontor already.
// Two things make that hold (F68-150, F68-151):
//   - a layer is reproducible: entries sorted by path, owner 0:0 without
//     names, every mtime SOURCE_DATE_EPOCH (else 0), ustar + pax, gzip without
//     a name or time — the same content gives the same digest on any machine;
//   - every blob is asked for with HEAD first, and only a missing one is sent.
// `--strip` (F68-152) removes the debug information from the ELF files of the
// `aiml` layer (strip --strip-debug, $STRIP) — copies only, the venv is not
// touched; symbols stay, so -rdynamic lookups and backtraces keep working.

struct OciBlob {
    std::string hex;
    std::string diffId;
    std::string title;
    std::string mediaType;
    uint64_t size = 0;
    fs::path path;
};

int64_t fixedMtime() {
    const char* const raw = std::getenv("SOURCE_DATE_EPOCH");
    int64_t ret_val = 0;
    if (raw != nullptr && !(*raw == 0)) {
        char* end = nullptr;
        const int64_t v = aiml::rt::text_to_long_long(raw, &end, 10);
        ret_val = (end != nullptr && *end == '\0' && v >= 0) ? static_cast<int64_t>(v) : 0;
    }
    return ret_val;
}

void tarOctal(char* field, size_t width, uint64_t value) {
    std::string digits;
    do { digits.insert(digits.begin(), static_cast<char>('0' + (value & 7))); value >>= 3; } while (value != 0);
    if (digits.size() > width - 1) { digits = std::string(width - 1, '7'); }   // only pax can say more
    std::string padded = std::string(width - 1 - digits.size(), '0') + digits;
    aiml::rt::mem_copy(field, padded.data(), width - 1);
    field[width - 1] = '\0';
}

bool tarWrite(std::ofstream& out, const char* data, size_t len) {
    out.write(data, static_cast<std::streamsize>(len));
    const size_t pad = (512 - len % 512) % 512;
    static const std::array<char, 512> zeros = {0};
    if (pad != 0) { out.write(zeros.data(), static_cast<std::streamsize>(pad)); }
    return static_cast<bool>(out);
}

void tarHeader(char* h, const std::string& name, char type, uint32_t mode, uint64_t size,
               int64_t mtime, const std::string& link) {
    std::memset(h, 0, 512);
    aiml::rt::mem_copy(h, name.data(), std::min<size_t>(name.size(), 100));
    tarOctal(&h[100], 8, mode);
    tarOctal(&h[108], 8, 0);
    tarOctal(&h[116], 8, 0);
    tarOctal(&h[124], 12, size);
    tarOctal(&h[136], 12, static_cast<uint64_t>(mtime));
    h[156] = type;
    aiml::rt::mem_copy(&h[157], link.data(), std::min<size_t>(link.size(), 100));
    aiml::rt::mem_copy(&h[257], "ustar", 6);
    aiml::rt::mem_copy(&h[263], "00", 2);
    std::memset(&h[148], ' ', 8);
    uint32_t sum = 0;
    for (int32_t i = 0; i < 512; ++i) { sum += static_cast<unsigned char>(h[i]); }
    std::array<char, 8> chk{};
    aiml::rt::text_write(chk.data(), sizeof chk, "%06o", sum);
    aiml::rt::mem_copy(&h[148], chk.data(), 7);
    h[155] = ' ';
}

std::string paxRecord(const std::string& key, const std::string& value) {
    std::string body = " " + key + "=" + value + "\n";
    size_t len = body.size() + 1;
    while (std::to_string(len).size() + body.size() != len) { ++len; }
    return std::to_string(len) + body;
}

// One layer entry: `rel` inside the image, read from `src` (a stripped copy or
// the venv's own file).
using LayerEntry = detail::ArchiveEntry;

bool writeTar(const std::vector<LayerEntry>& entries, const fs::path& tarFile, std::string& err) {
    std::ofstream out(tarFile, std::ios::binary | std::ios::trunc);
    if (!out) { err = "cannot write " + tarFile.string(); return false; }
    const int64_t mtime = fixedMtime();
    std::array<char, 512> h{};
    for (const LayerEntry& e : entries) {
        struct stat st;
        if (lstat(e.src.c_str(), &st) != 0) { err = "cannot stat " + e.src.string(); return false; }
        std::string name = e.rel;
        std::string link;
        char type{};
        uint64_t size = 0;
        if (S_ISDIR(st.st_mode)) { type = '5'; name += "/"; }
        else if (S_ISLNK(st.st_mode)) {
            type = '2';
            std::error_code ec;
            link = fs::read_symlink(e.src, ec).string();
            if (ec) { err = "cannot read the link " + e.src.string(); return false; }
        } else if (S_ISREG(st.st_mode)) { type = '0'; size = static_cast<uint64_t>(st.st_size); }
        else { err = e.src.string() + ": neither file, directory nor symlink"; return false; }
        std::string pax;
        if (name.size() > 100) { pax += paxRecord("path", name); }
        if (link.size() > 100) { pax += paxRecord("linkpath", link); }
        if (size > 0x1FFFFFFFFULL) { pax += paxRecord("size", std::to_string(size)); }
        if (!pax.empty()) {
            tarHeader(h.data(), "PaxHeaders/entry", 'x', (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH), pax.size(), mtime, "");
            out.write(h.data(), 512);
            if (!tarWrite(out, pax.data(), pax.size())) { err = "cannot write the archive"; return false; }
        }
        tarHeader(h.data(), name, type, static_cast<uint32_t>(st.st_mode & 0xFFF), size, mtime, link);
        out.write(h.data(), 512);
        if (type == '0') {
            std::ifstream in(e.src, std::ios::binary);
            if (!in) { err = "cannot read " + e.src.string(); return false; }
            std::vector<char> buf(1U << 20);
            uint64_t left = size;
            while (left > 0) {
                const size_t want = static_cast<size_t>(std::min<uint64_t>(left, buf.size()));
                in.read(buf.data(), static_cast<std::streamsize>(want));
                if (static_cast<size_t>(in.gcount()) != want) { err = e.src.string() + " changed while it was read"; return false; }
                out.write(buf.data(), static_cast<std::streamsize>(want));
                left -= want;
            }
            const size_t pad = (512 - size % 512) % 512;
            static const std::array<char, 512> zeros = {0};
            if (pad != 0) { out.write(zeros.data(), static_cast<std::streamsize>(pad)); }
        }
    }
    std::memset(h.data(), 0, 512);
    out.write(h.data(), 512);
    out.write(h.data(), 512);
    out.close();
    if (!out) { err = "cannot write " + tarFile.string(); return false; }
    return true;
}

// gzip without a file name and with mtime 0 (zlib's own header), level 6.
bool gzipFile(const fs::path& src, const fs::path& dst, std::string& err) {
    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in || !out) { err = "cannot gzip " + src.string(); return false; }
    z_stream zs;
    std::memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) { err = "zlib"; return false; }
    std::vector<char> inBuf(1U << 20);
    std::vector<char> outBuf(1U << 20);
    int32_t flush = Z_NO_FLUSH;
    do {
        in.read(inBuf.data(), static_cast<std::streamsize>(inBuf.size()));
        zs.avail_in = static_cast<uInt>(in.gcount());
        zs.next_in = reinterpret_cast<Bytef*>(inBuf.data());
        flush = in.eof() ? Z_FINISH : Z_NO_FLUSH;
        do {
            zs.avail_out = static_cast<uInt>(outBuf.size());
            zs.next_out = reinterpret_cast<Bytef*>(outBuf.data());
            const int32_t zrc = deflate(&zs, flush);
            if ((zrc != Z_OK) && (zrc != Z_STREAM_END) && (zrc != Z_BUF_ERROR)) {
                static_cast<void>(deflateEnd(&zs));
                err = "cannot compress " + dst.string();
                return false;
            }
            out.write(outBuf.data(), static_cast<std::streamsize>(outBuf.size() - zs.avail_out));
        } while (zs.avail_out == 0);
    } while (flush != Z_FINISH);
    static_cast<void>(deflateEnd(&zs));
    out.close();
    if (!out) { err = "cannot write " + dst.string(); return false; }
    return true;
}

bool isElf(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::array<char, 4> magic = {0};
    in.read(magic.data(), 4);
    return in.gcount() == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
}

// The layer blob of `entries` in `dir` (named by its sha256).
bool makeLayer(const std::vector<LayerEntry>& entries, const fs::path& dir, const std::string& title,
               OciBlob& blob, std::string& err) {
    fs::path tar = dir / (title + ".tar");
    if (!writeTar(entries, tar, err)) { return false; }
    blob.diffId = "sha256:" + sha256File(tar.string());
    fs::path gz = dir / (title + ".tar.gz");
    if (!gzipFile(tar, gz, err)) { return false; }
    std::error_code ec;
    fs::remove(tar, ec);
    blob.hex = sha256File(gz.string());
    if (blob.hex.empty()) { err = "cannot read back " + gz.string(); return false; }
    blob.size = static_cast<uint64_t>(fs::file_size(gz, ec));
    blob.path = gz;
    blob.title = title;
    blob.mediaType = "application/vnd.oci.image.layer.v1.tar+gzip";
    return true;
}

bool jsonBlob(const std::string& text, const fs::path& dir, const std::string& mediaType, OciBlob& blob,
              std::string& err) {
    fs::path tmp = dir / "json.tmp";
    if (!writeText(tmp, text, err)) { return false; }
    blob.hex = sha256File(tmp.string());
    blob.path = dir / blob.hex;
    std::error_code ec;
    fs::rename(tmp, blob.path, ec);
    if (ec) { err = "cannot place " + blob.path.string(); return false; }
    blob.size = text.size();
    blob.mediaType = mediaType;
    return true;
}

// The two layers of a venv (F68-150): which file goes where.
bool libsLayerFile(const std::string& rel) {
    bool ret_val = false;
    if (!(rel.rfind("lib/", 0) != 0) && !(rel.find('/', 4) != std::string::npos)) {
        std::string name = rel.substr(4);
        ret_val = name.rfind("lib", 0) == 0 && name.find(".so") != std::string::npos && name.rfind("libaiml", 0) != 0;
    }
    return ret_val;
}

// HEAD, then a monolithic upload (POST …/uploads/?digest=) when it is missing.
// `sent` is 1 when bytes went up, 0 when the registry had the blob.
bool pushBlob(const std::string& base, const std::string& repo, const OciBlob& blob, int32_t& sent,
              std::string& err) {
    int32_t status = 0;
    std::string body;
    const std::string digest = "sha256:" + blob.hex;
    if (!httpCall("HEAD", base + "/v2/" + repo + "/blobs/" + digest, {}, {}, status, body, err)) { return false; }
    if (status == 200) { sent = 0; return true; }
    if (status != 404) { err = "HEAD " + digest + ": HTTP " + std::to_string(status); return false; }
    if (!httpCall("POST", base + "/v2/" + repo + "/blobs/uploads/?digest=" + digest, blob.path, {}, status, body,
                  err, {{"Content-Type", "application/octet-stream"}}, true, 1800000)) {
        return false;
    }
    if (status != 201 && status != 202) {
        err = "upload " + blob.title + " " + digest + ": HTTP " + std::to_string(status) + " " + kontorMessage(body);
        return false;
    }
    sent = 1;
    return true;
}

int32_t cmdPublishOci(const fs::path& root, const std::string& kontorUrl, std::vector<std::string> tags,
                  const std::string& repoArg, bool strip) {
    if (kontorUrl.empty()) { return fail("publish --oci needs --kontor <url>"); }
    std::string version = firstLine(root / "lib" / "aiml.version");
    if (tags.empty()) {
        if (version.empty()) { return fail("no --tag and no lib/aiml.version to name the image by (F68-150)"); }
        tags.push_back(version);
    }
    for (const std::string& t : tags) {
        bool ok = !t.empty() && t.size() <= 128 && (aiml::ascii_isalnum(static_cast<unsigned char>(t[0])) != 0 || t[0] == '_');
        for (char ch : t) { ok = ok && (aiml::ascii_isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == '.' || ch == '-'); }
        if (!ok) { return fail("'" + t + "' is no OCI tag ([A-Za-z0-9_][A-Za-z0-9._-]{0,127})"); }
    }
    const std::string repo = repoArg.empty() ? "aiml" : repoArg;
    const std::string base = kontorBase(kontorUrl);
    std::error_code ec;
    fs::path work = cacheRoot() / "venv_oci" / std::to_string(getpid());
    fs::remove_all(work, ec);
    fs::create_directories(work / "strip", ec);
    if (ec) { return fail("cannot make " + work.string() + ": " + ec.message()); }
    std::string err;

    std::vector<std::string> rels;
    for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (ec) { return fail("cannot walk " + root.string() + ": " + ec.message()); }
        // F68-2: the venv's caches are this machine's, never part of the image.
        if (it.depth() == 0 && (it->path().filename() == "__aiml_cache" || it->path().filename() == "__exodus_cache")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it.depth() == 0 && it->path().filename() == ".lock") {   // F68-200
            it.disable_recursion_pending();
            continue;
        }
        // F68-182: kontor.env holds a token.  It never goes into an image, under no name a copy
        // or an editor gives it either.
        if (it.depth() == 0 && it->path().filename().string().find("kontor.env") != std::string::npos) {
            std::cout << "left out " << it->path().filename().string() << " (spec/68 F68-182)" << std::endl;
            if (it->is_directory(ec)) { it.disable_recursion_pending(); }
            continue;
        }
        rels.push_back(fs::relative(it->path(), root, ec).generic_string());
    }
    std::sort(rels.begin(), rels.end());
    std::vector<LayerEntry> libs;
    std::vector<LayerEntry> own;
    bool libsDir = false;
    size_t stripped = 0;
    for (const std::string& rel : rels) {
        fs::path src = root / rel;
        if (libsLayerFile(rel)) {
            if (!libsDir) { libs.push_back({"lib", root / "lib"}); libsDir = true; }
            libs.push_back({rel, src});
            continue;
        }
        fs::file_status st = fs::symlink_status(src, ec);
        if (strip && fs::is_regular_file(st) && isElf(src)) {
            fs::path copy = work / "strip" / std::to_string(stripped);
            const char* const tool = std::getenv("STRIP");
            const int32_t code = runProg({tool != nullptr && *tool != 0 ? tool : "strip", "--strip-debug", "-o", copy.string(), src.string()},
                               {}, {}, nullptr);
            if (code != 0) { return fail("strip " + rel + " exited " + std::to_string(code) + " (F68-152)"); }
            fs::permissions(copy, fs::status(src, ec).permissions(), ec);
            std::cout << "stripped " << rel << ": " << fs::file_size(src, ec) << " → " << fs::file_size(copy, ec)
                      << " bytes" << std::endl;
            src = copy;
            ++stripped;
        }
        own.push_back({rel, src});
    }
    if (own.empty()) { return fail(root.string() + " is empty"); }

    std::vector<OciBlob> layers;
    if (!libs.empty()) {
        OciBlob b;
        if (!makeLayer(libs, work, "libs", b, err)) { return fail(err); }
        layers.push_back(b);
    }
    {
        OciBlob b;
        if (!makeLayer(own, work, "aiml", b, err)) { return fail(err); }
        layers.push_back(b);
    }
    std::ostringstream cfg;
    cfg << "{\"architecture\":\"amd64\",\"config\":{},\"created\":\"1970-01-01T00:00:00Z\",\"os\":\"linux\","
           "\"rootfs\":{\"diff_ids\":[";
    for (size_t i = 0; i < layers.size(); ++i) { cfg << (i != 0 ? "," : "") << "\"" << layers[i].diffId << "\""; }
    cfg << "],\"type\":\"layers\"}}";
    OciBlob config;
    if (!jsonBlob(cfg.str(), work, "application/vnd.oci.image.config.v1+json", config, err)) { return fail(err); }
    std::ostringstream man;
    man << "{\"schemaVersion\":2,\"mediaType\":\"application/vnd.oci.image.manifest.v1+json\","
        << "\"config\":{\"mediaType\":\"" << config.mediaType << "\",\"digest\":\"sha256:" << config.hex
        << "\",\"size\":" << config.size << "},\"layers\":[";
    for (size_t i = 0; i < layers.size(); ++i) {
        man << (i != 0 ? "," : "") << "{\"mediaType\":\"" << layers[i].mediaType << "\",\"digest\":\"sha256:"
            << layers[i].hex << "\",\"size\":" << layers[i].size
            << ",\"annotations\":{\"org.opencontainers.image.title\":\"" << layers[i].title << "\"}}";
    }
    man << "]";
    if (!version.empty()) {
        man << ",\"annotations\":{\"org.opencontainers.image.version\":\"" << jsonEscape(version) << "\"}";
    }
    man << "}";
    OciBlob manifest;
    if (!jsonBlob(man.str(), work, "application/vnd.oci.image.manifest.v1+json", manifest, err)) { return fail(err); }

    uint64_t sentBytes = 0;
    std::vector<OciBlob> all = {config};
    all.insert(all.end(), layers.begin(), layers.end());
    for (OciBlob& b : all) {
        if (b.title.empty()) { b.title = "config"; }
        int32_t sent = 0;
        if (!pushBlob(base, repo, b, sent, err)) { return fail(err); }
        std::cout << (sent != 0 ? "sent   " : "there  ") << b.title << " sha256:" << b.hex << " (" << b.size
                  << " bytes)" << std::endl;
        if (sent != 0) { sentBytes += b.size; }
    }
    for (const std::string& t : tags) {
        int32_t status = 0;
        std::string body;
        if (!httpCall("PUT", base + "/v2/" + repo + "/manifests/" + t, manifest.path, {}, status, body, err,
                      {{"Content-Type", manifest.mediaType}})) {
            return fail(err);
        }
        if (status != 201 && status != 200) {
            return fail("PUT " + repo + ":" + t + ": HTTP " + std::to_string(status) + " " + kontorMessage(body));
        }
        std::cout << "tagged " << repo << ":" << t << " → sha256:" << manifest.hex << std::endl;
    }
    std::cout << "published " << root.string() << " as " << base << "/" << repo << " (" << layers.size()
              << " layers, " << sentBytes << " bytes sent)" << std::endl;
    fs::remove_all(work, ec);
    return 0;
}

// update --kontor, first choice (F68-153): the image `aiml:<tag>`, its layers
// unpacked in order into `tree`.  false = not there / not usable; the generic
// bundle is tried next.  `digest` = the manifest's sha256 when true.
bool fetchOci(const std::string& base, const std::string& tag, const fs::path& at, const fs::path& tree,
              std::string& digest, std::string& why) {
    std::error_code ec;
    fs::path manFile = at / "manifest.json";
    int32_t status = 0;
    std::string body;
    std::string err;
    if (!httpCall("GET", base + "/v2/aiml/manifests/" + tag, {}, manFile, status, body, err,
                  {{"Accept", "application/vnd.oci.image.manifest.v1+json"}})) { why = err; return false; }
    if (status != 200) { why = "aiml:" + tag + ": HTTP " + std::to_string(status); return false; }
    std::vector<std::string> digests;
    try {
        YAML::Node man = YAML::LoadFile(manFile.string());
        for (const auto& l : man["layers"]) { digests.push_back(l["digest"].as<std::string>()); }
    } catch (const std::exception& e) { why = "aiml:" + tag + ": " + e.what(); return false; }
    if (digests.empty()) { why = "aiml:" + tag + " has no layers"; return false; }
    fs::remove_all(tree, ec);
    fs::create_directories(tree, ec);
    for (const std::string& d : digests) {
        if (d.rfind("sha256:", 0) != 0 || d.size() != 71 || !allHex(d.substr(7))) { why = "bad digest " + d; return false; }
        // One blob cache for every tag: a layer an earlier update fetched is not fetched again.
        fs::path blob = cacheRoot() / "venv_oci_blobs" / (d.substr(7) + ".tar.gz");
        fs::create_directories(blob.parent_path(), ec);
        if (sha256File(blob.string()) != d.substr(7)) {
            if (!httpCall("GET", base + "/v2/aiml/blobs/" + d, {}, blob, status, body, err)) { why = err; return false; }
            if (status != 200) { why = d + ": HTTP " + std::to_string(status); return false; }
            if (sha256File(blob.string()) != d.substr(7)) { why = d + ": the bytes do not match"; return false; }
        }
        if (aiml_compress_untar(blob.string().c_str(), tree.string().c_str()) != 0) { why = d + ": not a tar.gz"; return false; }
    }
    digest = sha256File(manFile.string());
    return true;
}

// The release tags of the image `aiml` in kontor (F68-181); commits and pointers such as
// selfbuild-seed are no versions.
bool kontorReleases(const std::string& base, std::vector<std::pair<std::vector<long>, std::string>>& out,
                    std::string& err) {
    const std::string url = base + "/v2/aiml/tags/list";
    std::string body;
    if (!httpGet(url, {}, body, err)) { return false; }
    try {
        const YAML::Node doc = YAML::Load(body);
        const std::vector<std::string> tags = strList(doc["tags"]);
        for (const std::string& tag : tags) {
            std::vector<long> v;
            if (tag.size() > 1 && tag[0] == 'v' && parseVersion(tag, v)) { out.emplace_back(v, tag); }
        }
    } catch (const std::exception& e) {
        err = url + ": " + e.what();
        return false;
    }
    return true;
}

// F68-174: a package file → its tree.  `top` is the one directory in it, or the tree itself
// when bin/ or lib/ lie at its root (the form kontor's generic store keeps).
bool unpackPackage(const fs::path& archive, const fs::path& tree, fs::path& top, std::string& hex,
                   std::string& err) {
    std::error_code ec;
    hex = sha256File(archive.string());
    if (hex.empty()) { err = "cannot read " + archive.string(); return false; }
    const fs::path sumFile = archive.string() + ".sha256";
    if (fs::is_regular_file(sumFile, ec)) {
        std::string want = firstLine(sumFile);
        want = want.substr(0, want.find_first_of(" \t"));
        if (want != hex) {
            err = archive.filename().string() + " has sha256 " + hex + ", its .sha256 says " + want +
                  " — nothing changed (F68-132)";
            return false;
        }
    }
    fs::remove_all(tree, ec);
    fs::create_directories(tree, ec);
    if (ec) { err = "cannot make " + tree.string() + ": " + ec.message(); return false; }
    if (aiml_compress_untar(archive.string().c_str(), tree.string().c_str()) != 0) {
        err = archive.string() + ": not a readable tar.gz (F68-132)";
        return false;
    }
    top = tree;
    if (!fs::is_directory(tree / "bin", ec) && !fs::is_directory(tree / "lib", ec)) {
        std::vector<fs::path> entries;
        for (const auto& ent : fs::directory_iterator(tree, ec)) { entries.push_back(ent.path()); }
        if (entries.size() != 1 || !fs::is_directory(entries[0], ec)) {
            err = archive.string() + " unpacks to " + std::to_string(entries.size()) +
                  " entries — one directory is expected (F68-132)";
            return false;
        }
        top = entries[0];
    }
    return true;
}

int32_t cmdUpdate(const fs::path& root, const std::string& wantVersion, const std::string& githubRepo,
              const std::string& kontorUrl, const std::string& pathArg, bool checkOnly) {
    std::error_code ec;
    std::string err;
    if (!kontorUrl.empty() && wantVersion.empty() && !gKontor.present) {
        return fail("update --kontor needs --version <v> — kontor's generic store has no listing (F68-130)");
    }
    const int32_t sources = (kontorUrl.empty() ? 0 : 1) + (githubRepo.empty() ? 0 : 1) + (pathArg.empty() ? 0 : 1);
    if (sources > 1) { return usage(); }

    // F68-131: the venv's version and its major.
    std::string current = firstLine(root / "lib" / "aiml.version");
    std::vector<long> curV;
    const bool released = parseVersion(current, curV);
    std::vector<long> wantV;
    bool want_ok = true;
    if (!wantVersion.empty()) { want_ok = parseVersion(wantVersion, wantV); }
    if (!want_ok) {
        return fail("'" + wantVersion + "' is no version (F68-116)");
    }
    if (!released && wantVersion.empty() && pathArg.empty()) {
        return fail(root.string() + " has no released version (" +
                    (current.empty() ? std::string("no lib/aiml.version") : current) +
                    ") — name the release to take with --version <v> (F68-131)");
    }
    if (released && !wantVersion.empty() && wantV[0] != curV[0]) {
        return fail(wantVersion + " is of major " + std::to_string(wantV[0]) + ", the venv of major " +
                    std::to_string(curV[0]) + " — another major is a new venv, not an update (F68-131)");
    }

    std::string tag;
    std::string archiveUrl;
    std::string sumUrl;
    std::string source;
    fs::path archive;                                      // --path: the file itself (F68-174)
    fs::path rel;
    std::string hex;
    if (!pathArg.empty()) {
        archive = fs::weakly_canonical(fs::absolute(pathArg), ec);
        if (ec || !fs::is_regular_file(archive, ec)) { return fail("--path " + pathArg + ": no such file"); }
        if (!unpackPackage(archive, cacheRoot() / "venv_update" / "_path" / "tree", rel, hex, err)) { return fail(err); }
        tag = firstLine(rel / "lib" / "aiml.version");
        std::vector<long> fileV;
        if (!parseVersion(tag, fileV)) {
            return fail(archive.string() + " is no package of aiml: " +
                        (tag.empty() ? "it has no lib/aiml.version" : "lib/aiml.version says '" + tag + "'") +
                        " (F68-174)");
        }
        if (!wantVersion.empty() && cmpVersion(fileV, wantV) != 0) {
            return fail(archive.string() + " is " + tag + ", not " + wantVersion + " (F68-174)");
        }
        if (released && fileV[0] != curV[0]) {
            return fail(tag + " is of major " + std::to_string(fileV[0]) + ", the venv of major " +
                        std::to_string(curV[0]) + " — another major is a new venv, not an update (F68-131)");
        }
        source = "path:" + archive.string();
    } else if (kontorUrl.empty()) {
        std::string repo = githubRepo.empty() ? "Pymann/aiml" : githubRepo;
        std::vector<GithubRelease> rels;
        if (!githubReleases(repo, rels, err)) { return fail(err); }
        const GithubRelease* pick = nullptr;
        for (const GithubRelease& r : rels) {
            if (!wantVersion.empty()) {
                if (cmpVersion(r.version, wantV) == 0) { pick = &r; }
                continue;
            }
            if (r.version[0] != curV[0]) { continue; }
            if (pick == nullptr || cmpVersion(r.version, pick->version) > 0) { pick = &r; }
        }
        if (pick == nullptr) {
            return fail(wantVersion.empty()
                ? "no release of major " + std::to_string(curV[0]) + " in " + repo + " (F68-131)"
                : "no release " + wantVersion + " in " + repo + " (F68-131)");
        }
        if (wantVersion.empty() && cmpVersion(pick->version, curV) <= 0) {
            std::cout << root.string() << " is up to date: " << current << " (newest of major " << curV[0]
                      << " in " << repo << ": " << pick->tag << ")" << std::endl;
            return 0;
        }
        if (pick->archiveUrl.empty() || pick->sumUrl.empty()) {
            return fail(pick->tag + " in " + repo + " has no aiml-" + pick->tag +
                        "-linux-x86_64.tar.gz with its .sha256 (F68-132)");
        }
        tag = pick->tag;
        archiveUrl = pick->archiveUrl;
        sumUrl = pick->sumUrl;
        source = "github:" + repo;
    } else {
        tag = wantVersion;
        if (tag.empty()) {                                 // F68-181: the newest of the venv's major
            std::vector<std::pair<std::vector<long>, std::string>> rels;
            if (!kontorReleases(kontorBase(kontorUrl), rels, err)) { return fail(err); }
            const std::pair<std::vector<long>, std::string>* pick = nullptr;
            for (const auto& one : rels) {
                if (one.first[0] != curV[0]) { continue; }
                if (pick == nullptr || cmpVersion(one.first, pick->first) > 0) { pick = &one; }
            }
            if (pick == nullptr) {
                return fail("no release of major " + std::to_string(curV[0]) + " in kontor at " +
                            kontorBase(kontorUrl) + " (F68-131)");
            }
            if (cmpVersion(pick->first, curV) <= 0) {
                std::cout << root.string() << " is up to date: " << current << " (newest of major " << curV[0]
                          << " in kontor: " << pick->second << ")" << std::endl;
                return 0;
            }
            tag = pick->second;
        }
        archiveUrl = kontorBase(kontorUrl) + "/generic/aiml/" + tag + "/aiml-x86_64-linux.tar.gz";
        source = "kontor:" + kontorBase(kontorUrl);
    }
    std::string from = current.empty() ? std::string("(no version)") : current;
    if (checkOnly) {
        std::cout << from << " → " << tag << " (" << source << ")" << std::endl;
        return 0;
    }

    if (pathArg.empty()) {
    // F68-132: into the cache, checked, unpacked.
    fs::path at = cacheRoot() / "venv_update" / tag;
    fs::create_directories(at, ec);
    if (ec) { return fail("cannot make " + at.string() + ": " + ec.message()); }
    archive = at / (kontorUrl.empty() ? "aiml-" + tag + "-linux-x86_64.tar.gz" : "aiml-x86_64-linux.tar.gz");
    fs::path tree = at / "tree";
    bool fromOci = false;
    if (!kontorUrl.empty()) {                              // F68-153: the image first
        std::string why;
        fromOci = fetchOci(kontorBase(kontorUrl), tag, at, tree, hex, why);
        if (fromOci) {
            source += " (oci aiml:" + tag + ")";
            archive = at / "manifest.json";
        } else {
            std::cout << "no image aiml:" << tag << " in kontor (" << why << ") — the generic bundle" << std::endl;
        }
    }
    if (!fromOci) {
    // kontor gets its token (F68-63), GitHub never.
    std::string unused;
    const bool got = kontorUrl.empty() ? fetchTo(archiveUrl, archive, err) : httpGet(archiveUrl, archive, unused, err);
    if (!got) { return fail(err); }
    hex = sha256File(archive.string());
    if (hex.empty()) { return fail("cannot read back " + archive.string()); }
    if (!sumUrl.empty()) {
        fs::path sumFile = at / (archive.filename().string() + ".sha256");
        if (!fetchTo(sumUrl, sumFile, err)) { return fail(err); }
        std::string want = firstLine(sumFile);
        want = want.substr(0, want.find_first_of(" \t"));
        if (want != hex) {
            return fail(archive.filename().string() + " has sha256 " + hex + ", its .sha256 says " + want +
                        " — nothing changed (F68-132)");
        }
    }
    fs::remove_all(tree, ec);
    fs::create_directories(tree, ec);
    if (aiml_compress_untar(archive.string().c_str(), tree.string().c_str()) != 0) {
        return fail(archive.string() + ": not a readable tar.gz (F68-132)");
    }
    }
    rel = tree;
    if (kontorUrl.empty()) {
        std::vector<fs::path> top;
        for (const auto& ent : fs::directory_iterator(tree, ec)) { top.push_back(ent.path()); }
        if (top.size() != 1 || !fs::is_directory(top[0], ec)) {
            return fail(archive.string() + " unpacks to " + std::to_string(top.size()) +
                        " entries — one directory is expected (F68-132)");
        }
        rel = top[0];
    }
    }
    if (!fs::is_regular_file(rel / "bin" / "aiml", ec) || !fs::is_regular_file(rel / "lib" / "libaiml.so", ec)) {
        return fail(archive.string() + " has no bin/aiml and lib/libaiml.so (F68-132)");
    }
    std::string says = firstLine(rel / "lib" / "aiml.version");
    if (says != tag) {
        return fail(archive.string() + ": lib/aiml.version says '" + says + "', not " + tag + " (F68-132)");
    }

    // Fetched and checked; from here to the end the venv is this command's alone (F68-201).
    const VenvChange change(root, "aiml venv update to " + tag);
    if (!change.ok()) { return fail(change.why()); }

    // F68-133: what is replaced — bin/aiml and the files directly in lib/ and lib/wasm32/.
    std::vector<std::string> files = {"bin/aiml"};
    for (const char* sub : {"lib", "lib/wasm32"}) {
        fs::path d = rel / sub;
        if (!fs::is_directory(d, ec)) { continue; }
        std::vector<std::string> here;
        for (const auto& ent : fs::directory_iterator(d, ec)) {
            fs::file_status st = fs::symlink_status(ent.path(), ec);
            if (fs::is_regular_file(st) || fs::is_symlink(st)) {
                here.push_back(std::string(sub) + "/" + ent.path().filename().string());
            }
        }
        std::sort(here.begin(), here.end());
        files.insert(files.end(), here.begin(), here.end());
    }
    Records tools = readRecords(recordFile(root));
    auto toolOwning = [&](const std::string& f) -> std::string {
        for (const auto& kv : tools) {
            if (std::find(kv.second.files.begin(), kv.second.files.end(), f) != kv.second.files.end()) { return kv.first; }
        }
        return "";
    };
    for (const std::string& f : files) {
        std::string owner = toolOwning(f);
        if (owner.empty() || !fs::exists(root / f, ec)) { continue; }
        if (sha256File((root / f).string()) != sha256File((rel / f).string())) {
            return fail(f + " is the tool '" + owner + "''s, with other bytes than " + tag +
                        " brings — nothing changed (F68-133)");
        }
    }

    using fs::perms;
    const perms exec = perms::owner_all | perms::group_read | perms::group_exec | perms::others_read | perms::others_exec;
    const perms data = perms::owner_read | perms::owner_write | perms::group_read | perms::others_read;
    fs::create_directories(root / "lib" / "wasm32", ec);
    for (const std::string& f : files) {
        fs::path src = rel / f;
        fs::path dst = root / f;
        fs::create_directories(dst.parent_path(), ec);
        if (fs::is_symlink(fs::symlink_status(src, ec))) {
            fs::path tmp = dst;
            tmp += ".tmp." + std::to_string(getpid());
            fs::remove(tmp, ec);
            fs::create_symlink(fs::read_symlink(src, ec), tmp, ec);
            if (!ec) { fs::rename(tmp, dst, ec); }
            if (ec) { return fail("cannot place " + dst.string() + ": " + ec.message()); }
            continue;
        }
        const bool isExec = (fs::status(src, ec).permissions() & perms::owner_exec) != perms::none;
        if (!installFile(src, dst, (f == "bin/aiml" || isExec) ? exec : data, err)) { return fail(err); }
    }
    if (fs::is_empty(root / "lib" / "wasm32", ec)) { fs::remove(root / "lib" / "wasm32", ec); }
    // F68-139: the built-in libraries of the new release replace those of the old one.
    if (!placeBuiltinLibs(rel / "lib", root, tag, err)) { return fail(err); }

    // The previous update's files that this release no longer has.
    size_t dropped = 0;
    try {
        YAML::Node prev = YAML::LoadFile(releaseRecordFile(root).string());
        const std::vector<std::string> prevFiles = strList(prev["files"]);
        for (const std::string& f : prevFiles) {
            if (std::find(files.begin(), files.end(), f) != files.end() || !toolOwning(f).empty()) { continue; }
            if (fs::remove(root / f, ec)) { ++dropped; }
        }
    } catch (const std::exception&) {}

    std::ostringstream ss;
    ss << "{\"version\": \"" << jsonEscape(tag) << "\", \"source\": \"" << jsonEscape(source)
       << "\", \"digest\": \"sha256:" << hex << "\", \"files\": [";
    for (size_t i = 0; i < files.size(); ++i) { ss << (i != 0 ? ", \"" : "\"") << jsonEscape(files[i]) << "\""; }
    ss << "]}\n";
    if (!writeText(releaseRecordFile(root), ss.str(), err)) { return fail(err); }
    std::cout << "updated " << root.string() << ": " << from << " → " << tag << " (" << files.size()
              << " files, sha256:" << hex << (dropped != 0 ? ", " + std::to_string(dropped) + " old file(s) removed" : "")
              << ") from " << source << "\n  installed tools are not rebuilt; `install <name>` again rebuilds "
                 "one with the new compiler (F68-134)" << std::endl;
    return 0;
}

// ── §3.2: the venv's environment ──────────────────────────────────────────

// What AIML_VENV was before enterOwnVenv() looked at it.
std::string gStartVenv;

void setVenvEnv(const fs::path& root) {
    const std::string bin = (root / "bin").string();
    const char* const old = std::getenv("PATH");
    const std::string path = old != nullptr ? old : "";
    static_cast<void>(setenv("AIML_VENV", root.c_str(), 1));
    static_cast<void>(setenv("AIML", (bin + "/aiml").c_str(), 1));
    if (path != bin && path.rfind(bin + ":", 0) != 0) {
        static_cast<void>(setenv("PATH", (path.empty() ? bin : bin + ":" + path).c_str(), 1));
    }
}

// F68-186: a new shell with everything the old one exported, in the venv this aiml lies in.
int32_t cmdActivate() {
    const std::string root = ownRoot();
    if (root.empty()) {
        return fail("activate: this aiml lies in no venv — run <venv>/bin/aiml venv activate (spec/68 F68-186)");
    }
    const char* const marker = std::getenv("AIML_VENV_SHELL");
    if (marker != nullptr && root == marker && gStartVenv == root) {
        std::cout << root << " is active in this shell already — leave it with exit" << std::endl;
        return 0;
    }
    setVenvEnv(root);
    static_cast<void>(setenv("AIML_VENV_SHELL", root.c_str(), 1));
    const char* const sh = std::getenv("SHELL");
    const std::string shell = sh != nullptr && *sh != 0 ? sh : "/bin/sh";
    std::cout << root << " is active — leave it with exit" << std::endl;
    static_cast<void>(execlp(shell.c_str(), shell.c_str(), static_cast<char*>(nullptr)));
    return fail("activate: cannot start " + shell + " ($SHELL)");
}

}  // namespace

// F68-200: after a change this process still is the old compiler; the new one takes over, with
// the same arguments.  Comes back only when it cannot be started.
static void startAgain(const fs::path& aiml) {
    std::ifstream in("/proc/self/cmdline", std::ios::binary);
    std::vector<std::string> args;
    std::string one;
    while (std::getline(in, one, '\0')) { args.push_back(one); }
    if (args.empty()) { return; }
    std::vector<char*> argv;
    for (std::string& a : args) { argv.push_back(a.data()); }
    argv.push_back(nullptr);
    static_cast<void>(execv(aiml.c_str(), argv.data()));
}

// F68-185: an aiml in a venv gives itself — and with that everything it starts — the venv's
// environment.  Another venv's is replaced as a whole; in its own, what the caller set stays.
void enterOwnVenv() {
    const char* const v = std::getenv("AIML_VENV");
    gStartVenv = v != nullptr ? v : "";
    const std::string root = ownRoot();
    std::error_code ec;
    // F68-200: an aiml from elsewhere uses the venv AIML_VENV names (its packages, its library).
    const bool named = root.empty() && !gStartVenv.empty() && isVenv(gStartVenv);
    const bool waited = useVenv(named ? fs::canonical(gStartVenv, ec) : fs::path(root));
    if (root.empty()) { return; }
    if (waited) { startAgain(fs::path(root) / "bin" / "aiml"); }
    const bool other = !gStartVenv.empty() && !fs::equivalent(gStartVenv, root, ec);
    const char* const a = std::getenv("AIML");
    const std::string compiler = a != nullptr ? a : "";
    const char* const p = std::getenv("PATH");
    const std::string path = p != nullptr ? p : "";
    setVenvEnv(root);
    if (!other) {
        if (!compiler.empty()) { static_cast<void>(setenv("AIML", compiler.c_str(), 1)); }
        const std::string bin = (fs::path(root) / "bin").string();
        if ((":" + path + ":").find(":" + bin + ":") != std::string::npos) {
            static_cast<void>(setenv("PATH", path.c_str(), 1));
        }
    }
}

std::string ownRoot() {
    static const std::string root = [] {
        fs::path img = ownImage();
        if (img.empty()) { return std::string(); }
        fs::path dir = img.parent_path();
        bool placed = (img.filename() == "aiml" && dir.filename() == "bin")
                   || (img.filename() == "libaiml.so" && dir.filename() == "lib");
        return placed && isVenv(dir.parent_path()) ? dir.parent_path().string() : std::string();
    }();
    return root;
}

// F68-121: the project a compile in this working directory belongs to — `name` of
// aiml.tool.json, else of exodus.json; "" when neither names one.
std::string projectName() {
    std::string ret_val = "";
    for (const char* const file : {"aiml.tool.json", "exodus.json"}) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) { continue; }
        try {
            const YAML::Node doc = YAML::LoadFile(file);   // JSON is YAML
            if (doc.IsMap() && doc["name"] && doc["name"].IsScalar()) { ret_val = doc["name"].Scalar(); }
        } catch (const std::exception&) {}                 // who builds that file reports it
        if (!ret_val.empty()) { break; }
    }
    return ret_val;
}

// F68-121: <venv>/assets/<project>, "" when the venv has no such package.
std::string projectAssetRoot(const std::string& venvRoot) {
    std::string ret_val = "";
    if (!venvRoot.empty()) {
        const std::string project = projectName();
        std::error_code ec;
        const fs::path dir = assetDir(venvRoot) / project;
        // A package name only: "..", "a/b" or "" never leave <venv>/assets.
        if (assetPackageName(project) && fs::is_directory(dir, ec)) { ret_val = dir.string(); }
    }
    return ret_val;
}

std::string ownAssetRoot() {
    const std::string root = ownRoot();
    static bool told = false;
    if (!root.empty() && !told && projectName().empty()) {
        std::error_code ec;
        const fs::path dir = assetDir(root);
        if (fs::is_directory(dir, ec) && !fs::is_empty(dir, ec)) {
            told = true;
            std::cerr << "aiml: no project name here (aiml.tool.json or exodus.json) — no asset package of "
                      << dir.string() << " is used (spec/68 F68-121)" << std::endl;
        }
    }
    return projectAssetRoot(root);
}

namespace {

// F68-2: <venv>/<name> when this aiml lies in a venv, else $<var>, else <name>.
std::string cacheDir(const char* var, const char* name) {
    const std::string root = ownRoot();
    if (!root.empty()) { return (fs::path(root) / name).string(); }
    const char* const env = std::getenv(var);
    return env != nullptr && *env != 0 ? std::string(env) : std::string(name);
}

}  // namespace

std::string aimlCacheDir() { return cacheDir("AIML_CACHE", "__aiml_cache"); }
std::string exodusCacheDir() {
    std::string ret_val = cacheDir("EXODUS_CACHE", "__exodus_cache");
    // An aiml outside a venv (a build tree) with a venv active builds against that
    // venv's pinned packages, so a checkout carries no __exodus_cache of its own.
    if (ret_val == "__exodus_cache") {
        const char* const v = std::getenv("AIML_VENV");
        if (v != nullptr && *v != 0 && isVenv(v)) { ret_val = (fs::path(v) / "__exodus_cache").string(); }
    }
    return ret_val;
}

namespace {

// §2: create or update (F68-10…14).
int32_t createVenv(const fs::path& root, const std::string& runtimeArg) {
    std::error_code ec;
    // F68-13: missing, empty or a venv already.
    if (fs::exists(root, ec) && !(fs::is_directory(root, ec) && fs::is_empty(root, ec)) && !isVenv(root)) {
        return fail(root.string() + " exists and is not a venv (no " + kMarker + " in env); "
                    "choose a new or empty directory");
    }

    fs::path exe = runningBinary();
    if (exe.empty()) { return fail("cannot find the running compiler (/proc/self/exe)"); }
    fs::path runtime = findRuntime(exe, runtimeArg);
    if (runtime.empty()) {
        return fail(runtimeArg.empty()
            ? "no libaiml.so next to " + exe.string() + "; name it with --runtime <libaiml.so>"
            : "--runtime " + runtimeArg + ": no such file");
    }

    // F68-201: a venv that is there already may be in use.
    std::unique_ptr<VenvChange> change;
    if (isVenv(root)) { change = std::make_unique<VenvChange>(root, "aiml venv create " + root.string()); }
    if (change != nullptr && !change->ok()) { return fail(change->why()); }

    fs::create_directories(root / "bin", ec);
    if (!ec) { fs::create_directories(root / "lib" / "aiml", ec); }
    if (ec) { return fail("cannot create " + root.string() + ": " + ec.message()); }

    using fs::perms;
    const perms exec = perms::owner_all | perms::group_read | perms::group_exec
                     | perms::others_read | perms::others_exec;
    const perms data = perms::owner_read | perms::owner_write | perms::group_read | perms::others_read;
    std::string err;
    if (!installFile(exe, root / "bin" / "aiml", exec, err)) { return fail(err); }
    if (!installFile(runtime, root / "lib" / "libaiml.so", data, err)) { return fail(err); }
    // F68-94: the wasm32 runtime of a release (or of the venv we run from) comes along.
    fs::path wasmSrc = runtime.parent_path() / "wasm32";
    if (fs::is_directory(wasmSrc, ec)) {
        fs::path wasmDst = root / "lib" / "wasm32";
        fs::create_directories(wasmDst, ec);
        if (ec) { return fail("cannot create " + wasmDst.string() + ": " + ec.message()); }
        for (const auto& ent : fs::directory_iterator(wasmSrc, ec)) {
            if (!ent.is_regular_file(ec)) { continue; }
            if (!installFile(ent.path(), wasmDst / ent.path().filename(), data, err)) { return fail(err); }
        }
    }
    // F68-117: the version of a release comes along, next to the runtime it describes.
    fs::path stamp = runtime.parent_path() / "aiml.version";
    bool stamp_ok = true;
    if (fs::is_regular_file(stamp, ec)) { stamp_ok = installFile(stamp, root / "lib" / "aiml.version", data, err); }
    if (!stamp_ok) {
        return fail(err);
    }
    fs::path table = tableFile(root);
    if (!fs::exists(table, ec)) {
        if (!writeText(table, "{\"packages\": {}}\n", err)) { return fail(err); }
    }
    // F68-139: the built-in libraries of the runtime we take come along, as @<name>.
    if (!placeBuiltinLibs(runtime.parent_path(), root, firstLine(stamp), err)) { return fail(err); }
    if (!writeText(root / "env", envText(root.string()), err)) { return fail(err); }

    std::cout << "venv " << root.string() << "\n  use it with: . " << root.string() << "/env"
              << std::endl;
    return 0;
}

}  // namespace

int32_t runProgram(const std::vector<std::string>& args, const std::string& cwd,
               const std::vector<std::string>& env, std::string* out) {
    return runProg(args, cwd.empty() ? fs::path() : fs::path(cwd), env, out);
}

bool download(const std::string& url, const std::string& toFile, std::string& err, bool kontorAuth) {
    int32_t status = 0;
    std::string answer;
    // F68-63: KONTOR_TOKEN only when the caller says the URL is kontor's.
    if (!httpCall("GET", url, {}, fs::path(toFile), status, answer, err, {}, kontorAuth)) { return false; }
    if (status != 200) { err = url + ": HTTP " + std::to_string(status); return false; }
    return true;
}

std::string sha256File(const std::string& path) {
    char* const hex = aiml_sha256_file(path.c_str());
    return hex != nullptr ? std::string(hex) : std::string();
}

// ── §12: fetching pinned apt packages — `aiml venv deps fetch` ────────
// F68-154..158.  The build cache (__exodus_cache) pins each apt dependency by name,
// arch, version and sha256.  The former Python tool downloaded with `apt-get
// download`, which only sees versions still in the mirror index; Ubuntu drops
// superseded point releases, so a pinned (older) version stops resolving.
// This mirrors exodus's own fallback with the venv's own HTTP + sha256: try
// the mirror, else Launchpad's permanent +files archive, then verify.

// The newest .deb in a directory (there is at most one), or an empty path.
static fs::path firstDebIn(const fs::path& dir) {
    std::error_code ec;
    std::vector<fs::path> debs;
    if (fs::is_directory(dir, ec)) {
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            if (e.path().extension() == ".deb") { debs.push_back(e.path()); }
        }
    }
    std::sort(debs.begin(), debs.end());
    return debs.empty() ? fs::path() : debs.front();
}

// F68-156: Launchpad keeps a permanent copy of every published .deb, including
// the point releases Ubuntu drops from the mirror index.  The epoch (`N:`) is
// not part of the filename; try the package's arch, then `all`.  kontorAuth is
// off so KONTOR_TOKEN is never sent to launchpad.net.
static bool launchpadFetch(const std::string& name, const std::string& arch,
                           const std::string& version, const fs::path& dl,
                           std::string& err) {
    std::string bare = version;
    const size_t colon = bare.find(':');
    if (colon != std::string::npos) { bare = bare.substr(colon + 1); }
    // F68-156: the +files base is overridable (a local mirror, or a test
    // server) via AIML_LAUNCHPAD_BASE; it must end with a slash.
    const char* const baseEnv = std::getenv("AIML_LAUNCHPAD_BASE");
    std::string base = (baseEnv != nullptr && *baseEnv != 0)
                           ? std::string(baseEnv)
                           : "https://launchpad.net/ubuntu/+archive/primary/+files/";
    if (!base.empty() && base.back() != '/') { base.push_back('/'); }
    std::vector<std::string> arches = {arch};
    if (arch != "all") { arches.push_back("all"); }
    for (const std::string& a : arches) {
        std::string file = name + "_" + bare + "_" + a + ".deb";
        std::string url = base + file;
        for (int32_t attempt = 0; attempt < 3; ++attempt) {
            int32_t status = 0;
            std::string body;
            std::string e;
            fs::path to = dl / file;
            const bool ok = httpCall("GET", url, {}, to, status, body, e, {},
                               /*kontorAuth=*/false);
            if (ok && status == 200) { return true; }
            std::error_code ec;
            fs::remove(to, ec);  // a 404 page or a partial file
            if (ok && status == 404) { break; }  // not this arch; try the next
        }
    }
    err = name + ":" + arch + "=" + version +
          ": not in the mirror index and not on Launchpad";
    return false;
}

// Fetch one pinned .deb into the exodus cache layout
// apt/<name>/<arch>/<version>/{_download,payload}.  `how` is set to cached,
// mirror or launchpad.  A pinned digest is verified; a mismatch is an error.
static bool fetchPinnedDeb(const fs::path& cache, const std::string& name,
                           const std::string& arch, const std::string& version,
                           const std::string& digest, std::string& how,
                           std::string& err) {
    fs::path cdir = cache / "apt" / name / arch / version;
    fs::path dl = cdir / "_download";
    fs::path payload = cdir / "payload";
    std::error_code ec;

    if (fs::is_directory(payload, ec)) {
        fs::path deb = firstDebIn(dl);
        bool cached = !deb.empty();
        if (cached && !digest.empty()) { cached = sha256File(deb.string()) == digest; }
        if (cached) {
            how = "cached";
            return true;
        }
    }
    fs::remove_all(cdir, ec);
    fs::create_directories(dl, ec);
    if (ec) { err = "cannot make " + dl.string() + ": " + ec.message(); return false; }

    std::string out;
    const int32_t rc = runProg({"apt-get", "download", name + ":" + arch + "=" + version},
                     dl, {}, &out);
    fs::path deb = firstDebIn(dl);
    how = "mirror";
    if (rc != 0 || deb.empty()) {
        how = "launchpad";
        if (!launchpadFetch(name, arch, version, dl, err)) {
            fs::remove_all(cdir, ec);
            return false;
        }
        deb = firstDebIn(dl);
        if (deb.empty()) {
            err = name + ":" + arch + "=" + version + ": nothing was downloaded";
            fs::remove_all(cdir, ec);
            return false;
        }
    }

    std::string got = sha256File(deb.string());
    if (!digest.empty() && got != digest) {
        err = name + "=" + version + ": sha256 " + got + " != pinned " + digest;
        fs::remove_all(cdir, ec);
        return false;
    }

    fs::create_directories(payload, ec);
    const int32_t xrc = runProg({"dpkg-deb", "-x", deb.string(), payload.string()}, {},
                      {}, nullptr);
    if (xrc == 127) {
        err = "dpkg-deb is not on PATH (F68-157)";
        fs::remove_all(cdir, ec);
        return false;
    }
    if (xrc != 0) {
        err = "dpkg-deb -x failed for " + deb.filename().string();
        fs::remove_all(cdir, ec);
        return false;
    }
    return true;
}

// F68-154: read the apt_packages of the given exodus configs (or every
// exodus*.json in the venv when none is named) and fetch each pinned .deb.
static int32_t cmdDepsFetch(const fs::path& root,
                        const std::vector<std::string>& configArgs,
                        const std::string& cacheArg) {
    std::error_code ec;
    fs::path cache;
    if (!cacheArg.empty()) {
        cache = fs::absolute(cacheArg, ec);
    } else {
        cache = root / "__exodus_cache";      // F68-2: the venv's own, nowhere else
    }
    fs::create_directories(cache, ec);
    if (ec) { return fail("cannot make the cache " + cache.string() + ": " + ec.message()); }

    std::vector<fs::path> configs;
    if (!configArgs.empty()) {
        for (const std::string& c : configArgs) {
            fs::path p = fs::absolute(c, ec);
            if (!fs::is_regular_file(p, ec)) {
                return fail("no such config: " + c);
            }
            configs.push_back(p);
        }
    } else {
        for (const auto& ent : fs::directory_iterator(root, ec)) {
            const fs::path& f = ent.path();
            if (f.extension() == ".json" &&
                f.filename().string().rfind("exodus", 0) == 0) {
                configs.push_back(f);
            }
        }
        std::sort(configs.begin(), configs.end());
        if (configs.empty()) {
            return fail("no exodus*.json in " + root.string() +
                        " — name one with --config (F68-154)");
        }
    }

    // Collect unique pins (name, arch, version); keep a digest if any config
    // gives one.
    struct Pin { std::string name; std::string arch; std::string version; std::string digest; };
    std::map<std::string, Pin> pins;
    for (const fs::path& cfg : configs) {
        YAML::Node doc;
        try {
            doc = YAML::LoadFile(cfg.string());
        } catch (const std::exception& e) {
            return fail(cfg.string() + ": " + e.what());
        }
        YAML::Node apt = doc["apt_packages"];
        if (!apt || !apt.IsSequence()) { continue; }
        for (const auto& p : apt) {
            if (!p["name"] || !p["version"]) { continue; }
            Pin pin;
            pin.name = p["name"].as<std::string>();
            pin.arch = p["arch"] ? p["arch"].as<std::string>() : std::string("amd64");
            pin.version = p["version"].as<std::string>();
            pin.digest = p["digest"] ? p["digest"].as<std::string>() : std::string();
            std::string key = pin.name + "\t" + pin.arch + "\t" + pin.version;
            auto it = pins.find(key);
            if (it == pins.end()) { pins.emplace(key, pin); }
            else if (it->second.digest.empty()) { it->second.digest = pin.digest; } else {
                // No other case.
            }
        }
    }
    if (pins.empty()) {
        std::cout << "no apt_packages pinned in the given configs\n";
        return 0;
    }

    int32_t mirror = 0;
    int32_t launchpad = 0;
    int32_t cached = 0;
    int32_t errors = 0;
    for (const auto& kv : pins) {
        const Pin& pin = kv.second;
        std::string how;
        std::string err;
        if (!fetchPinnedDeb(cache, pin.name, pin.arch, pin.version, pin.digest,
                            how, err)) {
            std::cerr << "ERROR: " << err << "\n";
            ++errors;
            continue;
        }
        if (how == "launchpad") {
            ++launchpad;
            std::cout << "launchpad: " << pin.name << "=" << pin.version << "\n";
        } else if (how == "cached") {
            ++cached;
        } else {
            ++mirror;
        }
    }
    std::cout << pins.size() << " pinned packages -> " << cache.string() << ": "
              << mirror << " mirror, " << launchpad << " launchpad, " << cached
              << " cached";
    if (errors != 0) { std::cout << ", " << errors << " failed"; }
    std::cout << "\n";
    return errors != 0 ? 1 : 0;
}

int32_t command(int32_t argc, char** argv) {
    std::string dirArg;
    std::string runtimeArg;
    std::string verb;
    std::string name;
    std::string sub;
    std::string gitUrl;
    std::string ref;
    std::string pathArg;
    std::string kontorUrl;
    std::string versionArg;
    bool all = false;
    bool overwrite = false;
    bool checkOnly = false;
    std::string githubRepo;
    std::string repoArg;
    std::vector<std::string> tags;
    bool oci = false;
    bool strip = false;
    std::vector<std::string> configArgs;   // §12/§13: --config (repeatable)
    std::string cacheArg;                   // §12: --cache
    std::string outputArg;                  // §13: cdb -o/--output
    if (argc > 0 && std::string(argv[0]) == "activate") { return argc == 1 ? cmdActivate() : usage(); }
    const bool service = argc > 0 && std::string(argv[0]) == "service";   // §16: its own arguments
    if (service) { verb = "service"; }
    for (int32_t i = 0; i < (service ? 0 : argc); ++i) {
        std::string arg = argv[i];
        if (arg == "--runtime" && i + 1 < argc) { ++i; runtimeArg = argv[i]; }
        else if (arg == "--oci") { oci = true; }                                // §11
        else if (arg == "--strip") { strip = true; }
        else if (arg == "--tag" && i + 1 < argc) { ++i; tags.push_back(argv[i]); }
        else if (arg == "--repo" && i + 1 < argc) { ++i; repoArg = argv[i]; }
        else if (arg == "--git" && i + 1 < argc) { ++i; gitUrl = argv[i]; }
        else if (arg == "--ref" && i + 1 < argc) { ++i; ref = argv[i]; }
        else if (arg == "--path" && i + 1 < argc) { ++i; pathArg = argv[i]; }
        else if (arg == "--kontor" && i + 1 < argc) { ++i; kontorUrl = argv[i]; }
        else if (arg == "--version" && i + 1 < argc) { ++i; versionArg = argv[i]; }
        else if (arg == "--all") { all = true; }
        else if (arg == "--overwrite") { overwrite = true; }
        else if (arg == "--check") { checkOnly = true; }                       // §10
        else if (arg == "--github" && i + 1 < argc) { ++i; githubRepo = argv[i]; }
        else if (arg == "--config" && i + 1 < argc) { ++i; configArgs.push_back(argv[i]); }  // §12/§13
        else if (arg == "--cache" && i + 1 < argc) { ++i; cacheArg = argv[i]; }              // §12
        else if ((arg == "-o" || arg == "--output") && i + 1 < argc) { ++i; outputArg = argv[i]; }  // §13
        else if (!arg.empty() && arg[0] != '-') {
            // F68-3: `create <dir>` is the only form that names a directory.
            if (verb.empty()) { verb = arg; }
            else if (verb == "create" && dirArg.empty()) { dirArg = arg; }
            else if ((verb == "asset" || verb == "deps") && sub.empty()) { sub = arg; }   // §9/§12: <verb> <sub> [<name>]
            else if (verb != "create" && name.empty()) { name = arg; }
            else { return usage(); }
        }
        else { return usage(); }
    }
    if (verb.empty()) { return usage(); }

    std::error_code ec;
    if (verb == "create") {                                  // §2
        if (dirArg.empty()) { return usage(); }
        fs::path root = fs::weakly_canonical(fs::absolute(dirArg), ec);
        if (ec) { return fail("cannot resolve " + dirArg + ": " + ec.message()); }
        if (root.string().find('\'') != std::string::npos) {
            return fail("a venv path must not contain a single quote: " + root.string());
        }
        return createVenv(root, runtimeArg);
    }
    if (!runtimeArg.empty()) { return usage(); }             // --runtime: create only
    static const std::array<const char*, 8> kVerbs = {"install", "publish", "list", "remove", "asset", "deps", "cdb",
                                                     "service"};
    if (verb != "update" && std::find(kVerbs.begin(), kVerbs.end(), verb) == kVerbs.end()) {
        std::cerr << "aiml venv: unknown subcommand '" << verb << "' — a venv is made with "
                     "`aiml venv create " << verb << "`" << std::endl;
        return usage();
    }

    // F68-3: every other subcommand works on the ACTIVE venv: $AIML_VENV, else the
    // venv this aiml lies in.
    fs::path root;
    // What the caller said counts here, not what enterOwnVenv() made of it (F68-185): a verb
    // must not work on another venv than the one AIML_VENV names.
    if (const std::string& v = gStartVenv; !v.empty()) {
        root = fs::weakly_canonical(fs::absolute(v), ec);
        if (ec || !isVenv(root)) {
            return fail("AIML_VENV=" + v + " is not a venv — activate one with `. <venv>/env` "
                        "or create it with `aiml venv create <dir>`");
        }
    } else if (!ownRoot().empty()) {
        root = ownRoot();
    } else {
        return fail("no active venv — activate one with `. <venv>/env` "
                    "(or create it with `aiml venv create <dir>`)");
    }
    gActiveRoot = root;                                      // F68-2: its caches are its own,
    // for what runs in this process (cdb) and what it starts, too
    static_cast<void>(setenv("AIML_CACHE", (root / "__aiml_cache").c_str(), 1));
    static_cast<void>(setenv("EXODUS_CACHE", (root / "__exodus_cache").c_str(), 1));
    if (service) { return serviceCommand(root, std::vector<std::string>(&argv[1], &argv[argc])); }
    // F68-180/181: the venv's own kontor, for everything that asks kontor and names no other source.
    std::string kontorErr;
    if (!loadKontorEnv(root, kontorErr)) { return fail(kontorErr); }
    const bool otherSource = !gitUrl.empty() || !pathArg.empty() || !githubRepo.empty();
    const bool publishes = verb == "publish" || (verb == "asset" && sub == "publish");
    const bool fetches = verb == "install" || verb == "update" || (verb == "asset" && sub == "install");
    if (publishes || (fetches && (!otherSource || !kontorUrl.empty()))) { kontorUrl = chosenKontor(kontorUrl); }
    if (verb == "publish" && oci) {                          // §11: the venv itself as OCI layers
        return all || overwrite || !name.empty() || !pathArg.empty() ? usage()
                                                                     : cmdPublishOci(root, kontorUrl, tags, repoArg, strip);
    }
    if (oci || strip || !tags.empty() || !repoArg.empty()) { return usage(); }
    if (overwrite && verb != "publish" && !(verb == "asset" && sub == "publish")) {
        return usage();
    }                                    // F68-76/F68-125: publish only
    if (!cacheArg.empty() && verb != "deps") { return usage(); }                  // §12: deps fetch only
    if (!configArgs.empty() && verb != "deps" && verb != "cdb") { return usage(); }  // §12/§13
    if (!outputArg.empty() && verb != "cdb") { return usage(); }                  // §13: cdb only
    if (verb == "deps") {                                  // §12
        if (all || !name.empty()) { return usage(); }
        if (sub == "fetch") { return cmdDepsFetch(root, configArgs, cacheArg); }
        return usage();
    }
    if (verb == "cdb") {                                   // spec/68 §13: compile_commands.json
        if (all || !name.empty() || !sub.empty()) { return usage(); }
        // so $AIML_VENV in a config resolves; without it an unresolved variable is reported there
        static_cast<void>(setenv("AIML_VENV", root.c_str(), 1));
        std::vector<std::string> configs = configArgs;
        if (configs.empty()) { configs.push_back("exodus.json"); }
        return aiml::build::compileCommands(configs, outputArg.empty() ? "compile_commands.json" : outputArg);
    }
    if (verb == "asset") {                                 // §9
        if (all) { return usage(); }
        if (sub == "install") { return cmdAssetInstall(root, name, kontorUrl, versionArg, pathArg); }
        if (sub == "publish") { return cmdAssetPublish(root, name, versionArg, pathArg, kontorUrl, overwrite); }
        if (sub == "list")    { return name.empty() ? cmdAssetList(root) : usage(); }
        if (sub == "remove")  { return name.empty() ? usage() : cmdAssetRemove(root, name); }
        return usage();
    }
    if (verb == "install") {
        if (all) {
            if (!name.empty() || (!pathArg.empty() && !kontorUrl.empty())) { return usage(); }
            return pathArg.empty() ? cmdInstallAll(root, kontorUrl) : cmdInstallAllPath(root, pathArg);
        }
        return cmdInstall(root, name, gitUrl, ref, pathArg, kontorUrl, versionArg);
    }
    if (verb == "update") {                                  // §10
        return name.empty() && !all ? cmdUpdate(root, versionArg, githubRepo, kontorUrl, pathArg, checkOnly) : usage();
    }
    if ((checkOnly || !githubRepo.empty())) { return usage(); }
    if (verb == "publish") { return all ? usage() : cmdPublish(name, pathArg, kontorUrl, overwrite); }
    if (verb == "list")    { return name.empty() ? cmdList(root) : usage(); }
    if (verb == "remove")  { return name.empty() ? usage() : cmdRemove(root, name); }
    return usage();
}

// ── shared with package.cpp and service.cpp (venv_internal.h) ─────────────
namespace detail {

bool readManifest(const fs::path& root, Manifest& man, std::string& err) { return venv::readManifest(root, man, err); }
bool resolveFiles(const fs::path& srcDir, const Manifest& man, std::vector<FileEntry>& out, std::string& err) {
    return venv::resolveFiles(srcDir, man, out, err);
}
bool installFile(const fs::path& src, const fs::path& dst, fs::perms mode, std::string& err) {
    return venv::installFile(src, dst, mode, err);
}
bool writeText(const fs::path& dst, const std::string& text, std::string& err) { return venv::writeText(dst, text, err); }
bool copyPackage(const fs::path& from, const fs::path& to, const std::vector<fs::path>& skipPaths, std::string& err) {
    return venv::copyPackage(from, to, skipPaths, err);
}
bool writeTarGz(const std::vector<ArchiveEntry>& entries, const fs::path& file, std::string& err) {
    const fs::path tar = file.string() + ".tar.tmp";
    const bool ok = writeTar(entries, tar, err) && gzipFile(tar, file, err);
    std::error_code ec;
    fs::remove(tar, ec);
    return ok;
}
bool unpackPackage(const fs::path& archive, const fs::path& tree, fs::path& top, std::string& hex, std::string& err) {
    return venv::unpackPackage(archive, tree, top, hex, err);
}
std::string firstLine(const fs::path& file) { return venv::firstLine(file); }
std::string activeRoot() {
    std::string ret_val = ownRoot();
    if (!gStartVenv.empty() && isVenv(gStartVenv)) { ret_val = gStartVenv; }
    return ret_val;
}
bool useKontorEnv(const fs::path& root, std::string& err) { return loadKontorEnv(root, err); }
std::string kontorUrl(const std::string& given) { return kontorBase(chosenKontor(given)); }
std::string kontorToken() { return venv::kontorToken(); }
std::string kontorMessage(const std::string& body) { return venv::kontorMessage(body); }
bool httpCall(const std::string& method, const std::string& url, const fs::path& bodyFile, const fs::path& toFile,
              int32_t& status, std::string& body, std::string& err,
              const std::vector<std::pair<std::string, std::string>>& headers, int32_t timeoutMs) {
    return venv::httpCall(method, url, bodyFile, toFile, status, body, err, headers, true, timeoutMs);
}
int32_t publishOci(const fs::path& root, const std::string& url, const std::vector<std::string>& tags,
                   const std::string& repo) {
    return cmdPublishOci(root, url, tags, repo, false);
}
fs::path scratchDir(const std::string& name) { return cacheRoot() / name / std::to_string(getpid()); }

}  // namespace detail

}  // namespace venv
}  // namespace aiml
