// service.cpp — `aiml venv service` (spec/68 §16): the systemd services a tool declares in
// aiml.tool.json, set up for the venv the tool is installed in.
//
// The declaration is systemd's own unit layout as JSON.  aiml adds what only the venv knows
// (its place, AIML_VENV) and a few defaults, and passes everything else through as it is.
#include "venv.h"
#include "venv_internal.h"

#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <yaml-cpp/yaml.h>

namespace fs = std::filesystem;

namespace aiml {
namespace venv {

namespace {

const char* const kUnitMarker = "# aiml venv service: ";

int32_t fail(const std::string& msg) {
    std::cerr << "aiml venv service: " << msg << std::endl;
    return 1;
}

int32_t usage() {
    std::cerr << "usage: aiml venv service install <name> [--user] [--lan]\n"
                 "       aiml venv service remove <name> [--user]\n"
                 "       aiml venv service show <name> [--user] [--lan]\n"
                 "       aiml venv service list   (spec/68 §16)" << std::endl;
    return 1;
}

bool word(const std::string& s, bool dash) {
    if (s.empty()) { return false; }
    return std::all_of(s.begin(), s.end(), [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (dash && (c == '-' || c == '_'));
    });
}

// ── one unit ──────────────────────────────────────────────────────────────

using Values = std::vector<std::string>;
// In the order they were written: systemd reads ExecStartPre= lines one after the other.
using Section = std::vector<std::pair<std::string, Values>>;

struct Unit {
    Section unit;
    Section service;
    Section install;
};

Values* find(Section& s, const std::string& key) {
    for (auto& kv : s) {
        if (kv.first == key) { return &kv.second; }
    }
    return nullptr;
}

void set(Section& s, const std::string& key, const Values& v) {
    Values* const have = find(s, key);
    if (have != nullptr) { *have = v; }
    else { s.emplace_back(key, v); }
}

Section readSection(const YAML::Node& n) {
    Section out;
    if (!n || !n.IsMap()) { return out; }
    for (const auto& kv : n) {
        Values v;
        if (kv.second.IsSequence()) {
            for (const auto& one : kv.second) { v.push_back(one.as<std::string>()); }
        } else {
            v.push_back(kv.second.as<std::string>());
        }
        out.emplace_back(kv.first.as<std::string>(), v);
    }
    return out;
}

// The variable names an Environment= value sets: NAME=…, several in one value, quotes allowed.
std::vector<std::string> split(const std::string& value) {
    std::vector<std::string> out;
    std::string cur;
    char quote = 0;
    for (const char c : value) {
        if (quote != 0) { if (c == quote) { quote = 0; } cur += c; continue; }
        if (c == '"' || c == '\'') { quote = c; cur += c; continue; }
        if (c == ' ' || c == '\t') { if (!cur.empty()) { out.push_back(cur); cur.clear(); } continue; }
        cur += c;
    }
    if (!cur.empty()) { out.push_back(cur); }
    return out;
}

std::string variable(std::string assignment) {
    if (!assignment.empty() && (assignment[0] == '"' || assignment[0] == '\'')) { assignment.erase(0, 1); }
    return assignment.substr(0, assignment.find('='));
}

// Everything in `env` but the assignments of `name`.
Values without(const Values& env, const std::string& name) {
    Values out;
    for (const std::string& line : env) {
        std::string rest;
        const std::vector<std::string> parts = split(line);
        for (const std::string& a : parts) {
            if (variable(a) != name) { rest += (rest.empty() ? "" : " ") + a; }
        }
        if (!rest.empty()) { out.push_back(rest); }
    }
    return out;
}

// F68-192: $AIML_VENV and ${AIML_VENV} with the path that follows, normalized — systemd takes
// no `..` in a path, and a service's data lies next to the venv ($AIML_VENV/../data).
std::string inVenv(const std::string& value, const std::string& root) {
    std::string out;
    size_t at = 0;
    while (at < value.size()) {
        size_t len = 0;
        if (value.compare(at, 12, "${AIML_VENV}") == 0) { len = 12; }
        else if (value.compare(at, 10, "$AIML_VENV") == 0) {
            const char next = at + 10 < value.size() ? value[at + 10] : ' ';
            if (next != '_' && !word(std::string(1, next), false)) { len = 10; }
        }
        if (len == 0) { out += value[at]; ++at; continue; }
        at += len;
        std::string tail;
        if (at < value.size() && value[at] == '/') {
            const size_t end = value.find_first_of(" \t:;,\"'", at);
            tail = value.substr(at, end == std::string::npos ? end : end - at);
            at += tail.size();
        }
        std::string path = fs::path(root + tail).lexically_normal().string();
        if (path.size() > 1 && path.back() == '/') { path.pop_back(); }
        out += path;
    }
    return out;
}

struct Options {
    bool user = false;
    bool lan = false;
};

std::string invokingUser() {
    const char* const sudo = std::getenv("SUDO_USER");
    if (geteuid() == 0 && sudo != nullptr && *sudo != 0) { return sudo; }
    const struct passwd* const pw = getpwuid(geteuid());
    return pw != nullptr ? pw->pw_name : std::to_string(geteuid());
}

std::string unitName(const std::string& project, const std::string& name) { return project + "-" + name + ".service"; }

std::string marker(const std::string& root, const std::string& project) {
    return kUnitMarker + project + " of " + root;
}

Unit makeUnit(const std::string& root, const std::string& project, const std::string& name, const YAML::Node& decl,
              const Options& opt) {
    Unit u{readSection(decl["Unit"]), readSection(decl["Service"]), readSection(decl["Install"])};
    if (opt.lan && decl["lan"]) {                             // F68-194: laid over the rest
        const std::array<std::pair<const char*, Section*>, 3> sections = {
            {{"Unit", &u.unit}, {"Service", &u.service}, {"Install", &u.install}}};
        for (const auto& s : sections) {
            const Section over = readSection(decl["lan"][s.first]);
            for (const auto& kv : over) {
                Values* const have = find(*s.second, kv.first);
                if (kv.first != "Environment" || have == nullptr) { set(*s.second, kv.first, kv.second); continue; }
                Values env = *have;
                for (const std::string& line : kv.second) {
                    const std::vector<std::string> parts = split(line);
                    for (const std::string& a : parts) { env = without(env, variable(a)); }
                }
                env.insert(env.end(), kv.second.begin(), kv.second.end());
                *have = env;
            }
        }
    }
    for (Section* s : {&u.unit, &u.service, &u.install}) {
        for (auto& kv : *s) {
            for (std::string& v : kv.second) { v = inVenv(v, root); }
        }
    }
    // F68-191: AIML_VENV is the venv's, whatever the declaration says.
    Values env;
    if (const Values* const have = find(u.service, "Environment"); have != nullptr) { env = without(*have, "AIML_VENV"); }
    env.insert(env.begin(), "AIML_VENV=" + root);
    set(u.service, "Environment", env);

    if (find(u.unit, "Description") == nullptr) { set(u.unit, "Description", {project + " " + name}); }
    if (find(u.install, "WantedBy") == nullptr && u.install.empty()) {
        set(u.install, "WantedBy", {opt.user ? "default.target" : "multi-user.target"});
    }
    if (!opt.user) {
        if (find(u.service, "User") == nullptr && find(u.service, "DynamicUser") == nullptr) {
            set(u.service, "User", {invokingUser()});
        }
        if (!opt.lan && find(u.service, "IPAddressDeny") == nullptr && find(u.service, "IPAddressAllow") == nullptr) {
            set(u.service, "IPAddressDeny", {"any"});
            set(u.service, "IPAddressAllow", {"localhost"});
        }
    }
    return u;
}

std::string text(const std::string& root, const std::string& project, const Unit& u) {
    std::ostringstream ss;
    ss << marker(root, project) << "\n# Written by `aiml venv service install`; a change here is lost with the next one.\n";
    const std::array<std::pair<const char*, const Section*>, 3> sections = {
        {{"Unit", &u.unit}, {"Service", &u.service}, {"Install", &u.install}}};
    for (const auto& s : sections) {
        ss << "\n[" << s.first << "]\n";
        for (const auto& kv : *s.second) {
            for (const std::string& v : kv.second) { ss << kv.first << "=" << v << "\n"; }
        }
    }
    return ss.str();
}

// ── where units live, and the programs that handle them ───────────────────

// $AIML_SYSTEMD_DIR is for tests and for images built without a running systemd.
fs::path unitDir(const Options& opt) {
    const char* const dir = std::getenv("AIML_SYSTEMD_DIR");
    if (dir != nullptr && *dir != 0) { return dir; }
    if (!opt.user) { return "/etc/systemd/system"; }
    const char* const xdg = std::getenv("XDG_CONFIG_HOME");
    const char* const home = std::getenv("HOME");
    const fs::path base = xdg != nullptr && *xdg != 0 ? fs::path(xdg) : fs::path(home != nullptr ? home : "") / ".config";
    return base / "systemd" / "user";
}

// A system service is root's: sudo, when we are not.
int32_t privileged(std::vector<std::string> cmd, const Options& opt) {
    if (!opt.user && geteuid() != 0) { cmd.insert(cmd.begin(), "sudo"); }
    const int32_t rc = runProgram(cmd, "", {}, nullptr);
    if (rc == 127) { std::cerr << "aiml venv service: cannot run " << cmd[0] << std::endl; }
    return rc;
}

int32_t systemctl(std::vector<std::string> args, const Options& opt) {
    args.insert(args.begin(), "systemctl");
    if (opt.user) { args.insert(args.begin() + 1, "--user"); }
    return privileged(args, opt);
}

std::string readText(const fs::path& file) {
    std::ifstream in(file);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The units in `dir` that this command wrote for `project` of this venv ("" = every project).
std::vector<std::string> unitsOf(const fs::path& dir, const std::string& root, const std::string& project) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        if (ent.path().extension() != ".service" || !ent.is_regular_file(ec)) { continue; }
        const std::string first = detail::firstLine(ent.path());
        if (first.rfind(kUnitMarker, 0) != 0) { continue; }
        const std::string tail = " of " + root;
        const bool here = first.size() > tail.size() && first.compare(first.size() - tail.size(), tail.size(), tail) == 0;
        if (here && (project.empty() || first == marker(root, project))) { out.push_back(ent.path().filename().string()); }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool declared(const fs::path& root, const std::string& project, YAML::Node& doc, std::string& err) {
    const fs::path file = serviceFile(root, project);
    std::error_code ec;
    if (!word(project, true) || !fs::is_regular_file(file, ec)) {
        err = "'" + project + "' declares no services in " + root.string() +
              " — it is not installed here, or its aiml.tool.json has no \"service\" (spec/68 F68-190)";
        return false;
    }
    const std::string json = readText(file);
    if (!checkServices(json, err)) { err = file.string() + ": " + err; return false; }
    doc = YAML::Load(json);
    return true;
}

std::map<std::string, Unit> unitsFor(const fs::path& root, const std::string& project, const YAML::Node& doc,
                                     const Options& opt) {
    std::map<std::string, Unit> out;
    for (const auto& kv : doc) {
        const std::string name = kv.first.as<std::string>();
        out.emplace(unitName(project, name), makeUnit(root.string(), project, name, kv.second, opt));
    }
    return out;
}

int32_t stopAndDelete(const std::vector<std::string>& names, const Options& opt) {
    if (names.empty()) { return 0; }
    std::vector<std::string> off = {"disable", "--now"};
    off.insert(off.end(), names.begin(), names.end());
    int32_t rc = systemctl(off, opt);
    if (rc != 0) { return rc; }
    std::vector<std::string> rm = {"rm", "-f"};
    for (const std::string& n : names) { rm.push_back((unitDir(opt) / n).string()); }
    rc = privileged(rm, opt);
    if (rc != 0) { return rc; }
    return systemctl({"daemon-reload"}, opt);
}

// ── the verbs ─────────────────────────────────────────────────────────────

int32_t cmdInstall(const fs::path& root, const std::string& project, const Options& opt) {
    YAML::Node doc;
    std::string err;
    if (!declared(root, project, doc, err)) { return fail(err); }
    const std::map<std::string, Unit> units = unitsFor(root, project, doc, opt);
    const fs::path dir = unitDir(opt);
    std::error_code ec;

    // F68-195: a unit that somebody else wrote is not replaced.
    for (const auto& kv : units) {
        const fs::path at = dir / kv.first;
        if (!fs::exists(at, ec)) { continue; }
        const std::string first = detail::firstLine(at);
        if (first == marker(root.string(), project)) { continue; }
        const size_t of = first.rfind(kUnitMarker, 0) == 0 ? first.rfind(" of /") : std::string::npos;
        const std::string other = of == std::string::npos ? std::string() : first.substr(of + 4);
        if (!other.empty() && !fs::exists(other, ec)) { continue; }      // of a venv that is gone
        return fail(at.string() + " is there already and " +
                    (other.empty() ? std::string("was not written by `aiml venv service` — remove it first")
                                   : "belongs to the venv " + other + " — `service remove` it there first") +
                    " (spec/68 F68-195)");
    }

    const fs::path work = detail::scratchDir("venv_service");
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);
    struct Cleanup {
        fs::path dir;
        explicit Cleanup(fs::path d) : dir(std::move(d)) {}
        Cleanup(const Cleanup&) = delete;
        Cleanup& operator=(const Cleanup&) = delete;
        Cleanup(Cleanup&&) = delete;
        Cleanup& operator=(Cleanup&&) = delete;
        ~Cleanup() { std::error_code e; fs::remove_all(dir, e); }
    } const cleanup(work);
    std::vector<std::string> verify = {"systemd-analyze", "verify"};
    if (opt.user) { verify.insert(verify.begin() + 1, "--user"); }
    std::vector<std::string> names;
    for (const auto& kv : units) {
        if (!detail::writeText(work / kv.first, text(root.string(), project, kv.second), err)) { return fail(err); }
        verify.push_back((work / kv.first).string());
        names.push_back(kv.first);
    }
    // F68-195: systemd itself says whether the units are right, before any of them is placed.
    const int32_t checked = runProgram(verify, "", {}, nullptr);
    if (checked == 127) { std::cout << "no systemd-analyze: the units are not checked" << std::endl; }
    else if (checked != 0) { return fail("systemd refuses the units — nothing was set up (spec/68 F68-195)"); }

    // systemd wants every ReadWritePaths= to exist; ours are made, as the calling user.
    for (const auto& kv : units) {
        for (const auto& key : kv.second.service) {
            if (key.first != "ReadWritePaths") { continue; }
            for (const std::string& line : key.second) {
                const std::vector<std::string> paths = split(line);
                for (const std::string& p : paths) {
                    const bool near = p.rfind(root.parent_path().string() + "/", 0) == 0;
                    if (!near || fs::exists(p, ec)) { continue; }
                    fs::create_directories(p, ec);
                    if (ec) { return fail("cannot make " + p + ": " + ec.message()); }
                    std::cout << "made " << p << std::endl;
                }
            }
        }
    }

    // What an earlier version declared and this one does not goes away.
    std::vector<std::string> stale = unitsOf(dir, root.string(), project);
    stale.erase(std::remove_if(stale.begin(), stale.end(),
                               [&](const std::string& n) { return units.count(n) != 0; }), stale.end());
    int32_t rc = stopAndDelete(stale, opt);
    if (rc != 0) { return fail("cannot remove the old units (exit " + std::to_string(rc) + ")"); }

    for (const std::string& n : names) {
        rc = privileged({"install", "-D", "-m", "644", (work / n).string(), (dir / n).string()}, opt);
        if (rc != 0) { return fail("cannot write " + (dir / n).string() + " (exit " + std::to_string(rc) + ")"); }
    }
    for (const char* verb : {"daemon-reload", "enable", "restart"}) {
        std::vector<std::string> cmd = {verb};
        if (std::string(verb) != "daemon-reload") { cmd.insert(cmd.end(), names.begin(), names.end()); }
        rc = systemctl(cmd, opt);
        if (rc != 0) { return fail("systemctl " + std::string(verb) + " failed (exit " + std::to_string(rc) + ")"); }
    }
    for (const std::string& n : names) { std::cout << "set up " << n << std::endl; }
    const std::string user = opt.user ? " --user" : "";
    std::cout << (opt.lan ? "reachable from the network, as the services bind (--lan)"
                          : opt.user ? "systemd does not restrict a user service to this machine; the program's address decides"
                                     : "reachable from this machine only; --lan opens them")
              << "\n  state: systemctl" << user << " status '" << project << "-*'\n  log:   journalctl" << user << " -fu "
              << names.front() << std::endl;
    return 0;
}

int32_t cmdShow(const fs::path& root, const std::string& project, const Options& opt) {
    YAML::Node doc;
    std::string err;
    if (!declared(root, project, doc, err)) { return fail(err); }
    const std::map<std::string, Unit> units = unitsFor(root, project, doc, opt);
    for (const auto& kv : units) {
        std::cout << "# " << (unitDir(opt) / kv.first).string() << "\n" << text(root.string(), project, kv.second) << std::endl;
    }
    return 0;
}

int32_t cmdRemove(const fs::path& root, const std::string& project, const Options& opt) {
    const std::vector<std::string> names = unitsOf(unitDir(opt), root.string(), project);
    if (names.empty()) {
        return fail("no " + std::string(opt.user ? "user" : "system") + " services of '" + project + "' from " +
                    root.string() + " in " + unitDir(opt).string());
    }
    const int32_t rc = stopAndDelete(names, opt);
    if (rc != 0) { return fail("the services of " + project + " are not removed (exit " + std::to_string(rc) + ")"); }
    for (const std::string& n : names) { std::cout << "removed " << n << std::endl; }
    return 0;
}

int32_t cmdList(const fs::path& root) {
    std::error_code ec;
    size_t lines = 0;
    for (const auto& ent : fs::directory_iterator(serviceFile(root, "x").parent_path(), ec)) {
        const std::string project = ent.path().stem().string();
        YAML::Node doc;
        std::string err;
        if (!declared(root, project, doc, err)) { std::cerr << "aiml venv service: " << err << std::endl; continue; }
        const std::vector<std::string> sys = unitsOf(unitDir({false, false}), root.string(), project);
        const std::vector<std::string> usr = unitsOf(unitDir({true, false}), root.string(), project);
        for (const auto& kv : doc) {
            const std::string n = unitName(project, kv.first.as<std::string>());
            const bool s = std::find(sys.begin(), sys.end(), n) != sys.end();
            const bool u = std::find(usr.begin(), usr.end(), n) != usr.end();
            std::cout << n << "  " << (s ? "system service" : u ? "user service" : "not set up") << std::endl;
            ++lines;
        }
    }
    if (lines == 0) { std::cout << "no tool in " << root.string() << " declares services" << std::endl; }
    return 0;
}

}  // namespace

fs::path serviceFile(const fs::path& root, const std::string& project) {
    return root / "lib" / "aiml" / "aiml.services" / (project + ".json");
}

// F68-190: { "<name>": { "Unit": {…}, "Service": {…}, "Install": {…}, "lan": {…} } }
bool checkServices(const std::string& json, std::string& err) {
    auto sections = [&](const YAML::Node& n, const std::string& where, bool lan) {
        if (!n.IsMap()) { err = where + " is an object of systemd sections"; return false; }
        for (const auto& sec : n) {
            const std::string s = sec.first.as<std::string>();
            if (lan && s == "lan") { continue; }
            if (s != "Unit" && s != "Service" && s != "Install") {
                err = where + "." + s + ": the sections are Unit, Service and Install" + (lan ? ", and lan" : "");
                return false;
            }
            if (!sec.second.IsMap()) { err = where + "." + s + " is an object"; return false; }
            for (const auto& kv : sec.second) {
                const std::string key = kv.first.as<std::string>();
                bool ok = word(key, false);
                Values values;
                if (kv.second.IsScalar()) { values.push_back(kv.second.Scalar()); }
                else if (kv.second.IsSequence()) {
                    for (const auto& one : kv.second) {
                        ok = ok && one.IsScalar();
                        if (one.IsScalar()) { values.push_back(one.Scalar()); }
                    }
                } else { ok = false; }
                // A line break would be a second setting nobody sees in the declaration.
                for (const std::string& v : values) { ok = ok && v.find_first_of("\n\r") == std::string::npos; }
                if (!ok) { err = where + "." + s + "." + key + " is a value or a list of values, one line each"; return false; }
            }
        }
        return true;
    };
    bool ret_val = false;
    try {
        const YAML::Node doc = YAML::Load(json);
        ret_val = doc.IsMap() && doc.size() > 0;
        if (!ret_val) { err = "\"service\" names each service: { \"server\": { \"Service\": {…} } }"; }
        for (const auto& kv : doc) {
            if (!ret_val) { break; }
            const std::string name = kv.first.as<std::string>();
            const std::string where = "service." + name;
            if (!word(name, true)) { err = where + ": a name has letters, digits, '-' and '_'"; ret_val = false; break; }
            ret_val = sections(kv.second, where, true);
            if (ret_val && !(kv.second["Service"] && kv.second["Service"]["ExecStart"])) {
                err = where + " has no Service.ExecStart";
                ret_val = false;
            }
            if (ret_val && kv.second["lan"]) { ret_val = sections(kv.second["lan"], where + ".lan", false); }
        }
    } catch (const std::exception& e) {
        err = e.what();
        ret_val = false;
    }
    if (!ret_val) { err += " (spec/68 F68-190)"; }
    return ret_val;
}

int32_t serviceCommand(const fs::path& root, const std::vector<std::string>& args) {
    Options opt;
    std::string verb;
    std::string project;
    for (const std::string& a : args) {
        if (a == "--user") { opt.user = true; }
        else if (a == "--lan") { opt.lan = true; }
        else if (!a.empty() && a[0] != '-' && verb.empty()) { verb = a; }
        else if (!a.empty() && a[0] != '-' && project.empty()) { project = a; }
        else { return usage(); }
    }
    if (verb == "list") { return project.empty() && !opt.user && !opt.lan ? cmdList(root) : usage(); }
    if (project.empty()) { return usage(); }
    if (root.string().find_first_of(" \t%\"'\\$:;") != std::string::npos) {
        return fail("the path of the venv cannot stand in a unit: " + root.string() +
                    " (no blanks, %, quotes, \\, $, : or ;)");
    }
    if (verb == "install") { return cmdInstall(root, project, opt); }
    if (verb == "show") { return cmdShow(root, project, opt); }
    if (verb == "remove" && !opt.lan) { return cmdRemove(root, project, opt); }
    return usage();
}

}  // namespace venv
}  // namespace aiml
