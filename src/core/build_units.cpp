// build_units.cpp — see build_units.h (spec/68 F68-196).
#include "build_units.h"
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace aiml {
namespace build {

namespace {

fs::file_time_type mtimeOf(const fs::path& p, bool& exists) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    exists = !ec;
    return t;
}

std::string readText(const fs::path& p) {
    std::ifstream in(p);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The files a .d (Makefile form) names after the target's ':'.
std::vector<std::string> depNames(const fs::path& d) {
    const std::string all = readText(d);
    std::string flat;
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i] == '\\' && i + 1 < all.size() && all[i + 1] == '\n') { flat += ' '; ++i; continue; }
        flat += all[i];
    }
    const size_t nl = flat.find('\n');
    const std::string rule = nl == std::string::npos ? flat : flat.substr(0, nl);
    size_t colon = rule.find(": ");
    if (colon == std::string::npos) { colon = rule.find(':'); }
    std::vector<std::string> out;
    if (colon == std::string::npos) { return out; }
    std::stringstream ss(rule.substr(colon + 1));
    std::string w;
    while (ss >> w) { out.push_back(w); }
    return out;
}

std::vector<std::string> readList(const fs::path& p) {
    std::vector<std::string> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) { out.push_back(line); }
    }
    return out;
}

std::string joined(const std::vector<std::string>& cmd) {
    std::string line;
    for (const std::string& a : cmd) { line += (line.empty() ? "" : " ") + a; }
    return line;
}

fs::path beside(const fs::path& obj, const std::string& ext) {
    fs::path p = obj;
    p.replace_extension(ext);
    return p;
}

// Compiled again unless the object is there, built by the same command, and newer than the
// stamps and every file its .d names (all of which still exist); its facts are there too.
bool upToDate(const UnitPlan& plan, const fs::path& obj, const std::string& cmdLine) {
    bool have = false;
    const auto objT = mtimeOf(obj, have);
    if (!have) { return false; }
    std::error_code ec;
    if (!fs::is_regular_file(beside(obj, ".facts"), ec)) { return false; }
    if (readText(beside(obj, ".cmd")) != cmdLine + "\n") { return false; }
    bool e = false;
    for (const std::string& s : plan.stamps) {
        if (mtimeOf(s, e) > objT && e) { return false; }
    }
    const fs::path d = beside(obj, ".d");
    if (!fs::is_regular_file(d, ec)) { return false; }
    for (const std::string& dep : depNames(d)) {
        const auto t = mtimeOf(dep, e);
        if (!e || t > objT) { return false; }
    }
    return true;
}

struct Job {
    std::string src;
    fs::path obj;
    std::vector<std::string> cmd;
};

class Runner {
public:
    Runner(const UnitPlan& plan, const RunCapture& run, const std::function<void(const std::string&)>& say)
        : plan_(plan), run_(run), say_(say) {}

    // `jobs` compiles at a time.  A unit prints its output when it ends, whole; a line an
    // earlier unit printed already (a warning about a module several units read) is not
    // printed again.  The first failure is named; the running compiles finish first.
    bool runAll(const std::vector<Job>& todo, std::string& err) {
        if (todo.empty()) { return true; }
        int32_t jobs = plan_.jobs;
        if (jobs <= 0) { jobs = static_cast<int32_t>(std::max(1U, std::thread::hardware_concurrency())); }
        jobs = std::min<int32_t>(jobs, static_cast<int32_t>(todo.size()));
        std::atomic<size_t> next{0};
        std::atomic<bool> failed{false};
        auto worker = [&]() {
            for (;;) {
                if (failed) { return; }
                const size_t i = next++;
                if (i >= todo.size()) { return; }
                const Job& j = todo[i];
                std::string out;
                const int32_t rc = run_(j.cmd, plan_.env, out);
                print("  $ " + joined(j.cmd), out);
                std::error_code ec;
                if (rc != 0) {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (!failed) {
                        err = rc == 127 ? "compiling " + j.src + ": '" + j.cmd[0] + "' could not be run (not on PATH?)"
                                        : "compiling " + j.src + " failed (exit " + std::to_string(rc) + ")";
                    }
                    failed = true;
                    fs::remove(j.obj, ec);   // whatever is there is not this source's object
                    continue;
                }
                std::ofstream stamp(beside(j.obj, ".cmd"), std::ios::trunc);
                stamp << joined(j.cmd) << "\n";
            }
        };
        std::vector<std::thread> pool;
        for (int32_t i = 0; i < jobs; ++i) { pool.emplace_back(worker); }
        for (auto& th : pool) { th.join(); }
        return !failed;
    }

    void print(const std::string& head, const std::string& out) {
        std::lock_guard<std::mutex> lock(mu_);
        say_(head);
        std::stringstream ss(out);
        std::string line;
        while (std::getline(ss, line)) {
            if (line.empty() || printed_.insert(line).second) { say_(line); }
        }
    }

private:
    const UnitPlan& plan_;
    const RunCapture& run_;
    const std::function<void(const std::string&)>& say_;
    std::mutex mu_;
    std::set<std::string> printed_;
};

}  // namespace

fs::path unitObject(const fs::path& dir, const std::string& unit, const std::string& ext) {
    std::string sanitized;
    for (char c : unit) {
        sanitized += (aiml::ascii_isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_');
    }
    return dir / (sanitized + ext);
}

bool compileUnits(const UnitPlan& plan, const std::vector<std::string>& entries,
                  const std::function<fs::path(const std::string&)>& objectOf,
                  const RunCapture& run, const std::function<void(const std::string&)>& say,
                  std::vector<std::string>& objects, std::string& err) {
    Runner runner(plan, run, say);
    std::error_code ec;
    std::vector<fs::path> entryObjs;
    std::vector<fs::path> lists;
    std::vector<Job> todo;
    for (const std::string& src : entries) {
        const fs::path obj = objectOf(src);
        fs::create_directories(obj.parent_path(), ec);
        const fs::path list = beside(obj, ".imports");
        std::vector<std::string> cmd = {plan.compiler, fs::absolute(src).lexically_normal().string(), "-o",
                                        obj.string(), "--import-list=" + list.string()};
        cmd.insert(cmd.end(), plan.entryFlags.begin(), plan.entryFlags.end());
        cmd.insert(cmd.end(), plan.flags.begin(), plan.flags.end());
        if (!upToDate(plan, obj, joined(cmd)) || !fs::is_regular_file(list, ec)) {
            todo.push_back({src, obj, cmd});
        } else {
            say("  " + src + " is up to date");
        }
        entryObjs.push_back(obj);
        lists.push_back(list);
    }

    // The units, in the order the entries' lists name them.
    std::vector<std::string> units;
    std::set<std::string> seen;
    auto addUnits = [&]() {
        for (const fs::path& list : lists) {
            for (const std::string& u : readList(list)) {
                if (seen.insert(u).second) { units.push_back(u); }
            }
        }
    };
    std::set<std::string> handled;
    std::set<std::string> compiled;
    auto schedule = [&](std::vector<Job>& into) {
        for (const std::string& u : units) {
            if (!handled.insert(u).second) { continue; }
            const fs::path obj = unitObject(plan.dir, u, plan.objExt);
            std::vector<std::string> cmd = {plan.compiler, u, "-o", obj.string(), "--unit"};
            cmd.insert(cmd.end(), plan.unitFlags.begin(), plan.unitFlags.end());
            cmd.insert(cmd.end(), plan.flags.begin(), plan.flags.end());
            if (!upToDate(plan, obj, joined(cmd))) {
                into.push_back({u, obj, cmd});
                compiled.insert(u);
            }
        }
    };
    // The lists of the last build let the units start beside the entries; the units an
    // entry imports anew follow once its list is written.  The units of this build are
    // those the lists name now: a module an entry no longer imports is not one of them.
    addUnits();
    schedule(todo);
    if (!runner.runAll(todo, err)) { return false; }
    todo.clear();
    units.clear();
    seen.clear();
    addUnits();
    schedule(todo);
    if (!runner.runAll(todo, err)) { return false; }
    size_t fresh = 0;
    for (const std::string& u : units) { fresh += compiled.count(u) == 0 ? 1 : 0; }
    if (fresh != 0) {
        say("  " + std::to_string(fresh) + " of " + std::to_string(units.size()) + " imported modules are up to date");
    }

    // Only the modules the entries import now: one that left them is not linked.
    std::set<std::string> keep;
    std::vector<std::string> facts;
    for (const std::string& u : units) {
        const fs::path obj = unitObject(plan.dir, u, plan.objExt);
        objects.push_back(obj.string());
        keep.insert(beside(obj, "").string());
        facts.push_back(beside(obj, ".facts").string());
    }
    for (const fs::path& obj : entryObjs) {
        objects.push_back(obj.string());
        keep.insert(beside(obj, "").string());
        facts.push_back(beside(obj, ".facts").string());
    }
    std::sort(objects.begin(), objects.end());

    // The whole-build checks, over every unit's facts.
    const fs::path factsList = plan.dir / "build_facts.list";
    {
        std::ofstream out(factsList, std::ios::trunc);
        for (const std::string& f : facts) { out << f << "\n"; }
    }
    const std::vector<std::string> check = {plan.compiler, "--build-facts=" + factsList.string()};
    std::string out;
    const int32_t rc = run(check, plan.env, out);
    runner.print("  $ " + joined(check), out);
    if (rc != 0) {
        err = "the whole-build checks failed (exit " + std::to_string(rc) + ")";
        return false;
    }

    // What an earlier build left of modules no entry imports any more.
    static const std::set<std::string> kSide = {".o", ".ll", ".d", ".facts", ".cmd", ".imports"};
    std::vector<fs::path> stale;
    for (const auto& ent : fs::recursive_directory_iterator(plan.dir, ec)) {
        if (!ent.is_regular_file(ec)) { continue; }
        const fs::path& p = ent.path();
        if (kSide.count(p.extension().string()) == 0) { continue; }
        if (keep.count(beside(p, "").string()) == 0) { stale.push_back(p); }
    }
    for (const fs::path& p : stale) { fs::remove(p, ec); }
    return true;
}

}  // namespace build
}  // namespace aiml
