// package.cpp — `aiml package` (spec/68 §15): a built project as one tar.gz.
//
// What goes in is what `aiml venv install` places, read from the same aiml.tool.json; the
// licence files come from the project files in `configs`.  Nothing is built here and nothing
// is sent anywhere: `aiml package publish <file>` is the second, separate step.
#include "../sys/sha256.h"
#include "build.h"
#include "venv.h"
#include "venv_internal.h"

#include <elf.h>
#include <sys/utsname.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace aiml {
namespace venv {

namespace {

int32_t fail(const std::string& msg) {
    std::cerr << "aiml package: " << msg << std::endl;
    return 1;
}

int32_t usage() {
    std::cerr << "usage: aiml package [--version <v>] [-o <file.tar.gz>]\n"
                 "       aiml package publish <file.tar.gz> [--kontor <url>] [--tag <t>]... [--overwrite]   "
                 "(spec/68 §15)" << std::endl;
    return 1;
}

std::string arch() {
    struct utsname u{};
    return uname(&u) == 0 ? std::string(static_cast<const char*>(u.machine)) : std::string("x86_64");
}

// ── ELF: what a file needs, and where it looks (64 bit, little endian) ────
//
// Read and changed here and not by readelf and patchelf: a package is made on machines that
// have neither.  The search path is only ever shortened in place, so no offset moves.

struct ElfDyn {
    std::vector<char> bytes;
    std::vector<std::string> needed;
    size_t pathEntry = 0;       // file offset of the DT_RUNPATH/DT_RPATH entry, 0: none
    size_t pathText = 0;        // file offset of its string
    std::string path;
};

template <typename T>
bool readAt(const std::vector<char>& b, size_t off, T& out) {
    if (off > b.size() || b.size() - off < sizeof(T)) { return false; }
    std::memcpy(&out, &b[off], sizeof(T));
    return true;
}

std::string textAt(const std::vector<char>& b, size_t off) {
    std::string s;
    for (size_t i = off; i < b.size() && b[i] != '\0'; ++i) { s += b[i]; }
    return s;
}

// false: no dynamic 64-bit ELF file — nothing to look up, nothing to change.
bool readDyn(const fs::path& file, ElfDyn& out) {
    std::ifstream in(file, std::ios::binary);
    out.bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    Elf64_Ehdr eh{};
    if (!readAt(out.bytes, 0, eh) || std::memcmp(&eh.e_ident[0], ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB) {
        return false;
    }
    std::vector<Elf64_Phdr> loads;
    Elf64_Phdr dyn{};
    bool haveDyn = false;
    for (size_t i = 0; i < eh.e_phnum; ++i) {
        Elf64_Phdr ph{};
        if (!readAt(out.bytes, eh.e_phoff + i * sizeof(ph), ph)) { return false; }
        if (ph.p_type == PT_LOAD) { loads.push_back(ph); }
        if (ph.p_type == PT_DYNAMIC) { dyn = ph; haveDyn = true; }
    }
    if (!haveDyn) { return false; }
    std::vector<std::pair<size_t, Elf64_Dyn>> entries;
    uint64_t strtab = 0;
    for (size_t off = dyn.p_offset; off + sizeof(Elf64_Dyn) <= dyn.p_offset + dyn.p_filesz; off += sizeof(Elf64_Dyn)) {
        Elf64_Dyn d{};
        if (!readAt(out.bytes, off, d) || d.d_tag == DT_NULL) { break; }
        if (d.d_tag == DT_STRTAB) { strtab = d.d_un.d_ptr; }
        entries.emplace_back(off, d);
    }
    size_t strings = 0;
    for (const Elf64_Phdr& ph : loads) {
        if (strtab >= ph.p_vaddr && strtab < ph.p_vaddr + ph.p_filesz) { strings = strtab - ph.p_vaddr + ph.p_offset; }
    }
    if (strings == 0) { return false; }
    for (const auto& e : entries) {
        const size_t at = strings + e.second.d_un.d_val;
        if (e.second.d_tag == DT_NEEDED) { out.needed.push_back(textAt(out.bytes, at)); }
        // The loader ignores DT_RPATH where there is a DT_RUNPATH.
        if (e.second.d_tag == DT_RUNPATH || (e.second.d_tag == DT_RPATH && out.pathEntry == 0)) {
            out.pathEntry = e.first;
            out.pathText = at;
            out.path = textAt(out.bytes, at);
        }
    }
    return true;
}

// F68-172: the search path becomes `want`, as DT_RPATH.  Unlike DT_RUNPATH it also counts for
// the libraries the bundled libraries load, and most of those (a distribution's) have no path
// of their own.  The old text is wiped: it names directories of the build machine.
bool setPath(const fs::path& file, ElfDyn& elf, const std::string& want, std::string& err) {
    if (elf.path.size() < want.size()) {
        err = file.filename().string() + " has no room for the search path " + want +
              " — link it with -Wl,-rpath," + want + " (spec/68 F68-172)";
        return false;
    }
    std::memset(&elf.bytes[elf.pathText], 0, elf.path.size());
    std::memcpy(&elf.bytes[elf.pathText], want.data(), want.size());
    const Elf64_Sxword tag = DT_RPATH;
    std::memcpy(&elf.bytes[elf.pathEntry], &tag, sizeof tag);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(elf.bytes.data(), static_cast<std::streamsize>(elf.bytes.size()));
    out.close();
    if (!out) { err = "cannot write " + file.string(); return false; }
    elf.path = want;
    return true;
}

// Belongs to the target system (F68-171): glibc and its loader, the graphics driver stack,
// which has to match the kernel driver, and the C++ runtime — the host's libGL links it too,
// and a bundled older copy would win for the whole process.
bool hostLibrary(const std::string& so) {
    static const std::array<const char*, 22> kHost = {
        "ld-linux", "libc.", "libm.", "libmvec.", "libdl.", "libpthread.", "librt.", "libresolv.",
        "libgcc_s", "libstdc++", "libGL.", "libGLX", "libEGL", "libGLdispatch", "libOpenGL",
        "libgallium", "libdrm", "libgbm", "libvulkan", "libudev", "libsystemd", "linux-vdso"};
    return std::any_of(kHost.begin(), kHost.end(), [&](const char* h) { return so.rfind(h, 0) == 0; });
}

// The shared libraries of the pinned apt packages, by file name; the first one wins.
std::map<std::string, fs::path> pinnedLibraries(std::vector<std::string> payloads) {
    std::sort(payloads.begin(), payloads.end());
    payloads.erase(std::unique(payloads.begin(), payloads.end()), payloads.end());
    std::map<std::string, fs::path> out;
    for (const std::string& dir : payloads) {
        std::error_code ec;
        std::vector<fs::path> here;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec)) {
            const std::string name = it->path().filename().string();
            std::error_code fec;
            if (name.rfind("lib", 0) == 0 && name.find(".so") != std::string::npos && it->is_regular_file(fec)) {
                here.push_back(it->path());                 // is_regular_file follows a link
            }
        }
        std::sort(here.begin(), here.end());
        for (const fs::path& p : here) { out.emplace(p.filename().string(), p); }
    }
    return out;
}

// F68-171/172: the libraries the placed files load from the pinned packages, and the search
// paths that find them in lib/.
bool bundleLibraries(const fs::path& stage, const std::vector<std::string>& placed,
                     const std::vector<std::string>& payloads, size_t& bundled, std::string& err) {
    const std::map<std::string, fs::path> pinned = pinnedLibraries(payloads);
    const fs::perms data = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read;
    std::vector<std::string> queue = placed;
    const std::set<std::string> own(placed.begin(), placed.end());
    std::set<std::string> seen;
    for (size_t i = 0; i < queue.size(); ++i) {
        const std::string rel = queue[i];
        ElfDyn elf;
        if (!readDyn(stage / rel, elf)) { continue; }
        bool needsBundled = false;
        for (const std::string& so : elf.needed) {
            if (so.find('/') != std::string::npos) {
                err = rel + " loads " + so + " by its path on this machine — that library has no soname "
                      "(link it with -Wl,-soname,<name>, spec/68 F68-172)";
                return false;
            }
            if (own.count("lib/" + so) != 0) { needsBundled = true; continue; }
            const auto it = pinned.find(so);
            if (hostLibrary(so) || it == pinned.end()) { continue; }    // the target system has it
            needsBundled = true;
            if (!seen.insert(so).second) { continue; }
            std::error_code ec;
            if (!fs::exists(stage / "lib" / so, ec)) {
                if (!detail::installFile(fs::canonical(it->second, ec), stage / "lib" / so, data, err)) { return false; }
            }
            queue.push_back("lib/" + so);
            ++bundled;
        }
        const bool program = rel.rfind("bin/", 0) == 0;
        const std::string want = program ? "$ORIGIN/../lib" : "$ORIGIN";
        if (elf.pathEntry != 0) {
            if (elf.path.size() >= want.size() || needsBundled) {
                if (!setPath(stage / rel, elf, want, err)) { return false; }
            }
        } else if (needsBundled && own.count(rel) != 0) {
            err = rel + " loads libraries of this package and has no search path — link it with -Wl,-rpath," + want +
                  " (spec/68 F68-172)";
            return false;
        }
    }
    return true;
}

// Every directory and file below `stage`, sorted, under `top`/ ("" for none).
std::vector<detail::ArchiveEntry> entriesOf(const fs::path& stage, const std::string& top) {
    std::vector<detail::ArchiveEntry> out;
    std::error_code ec;
    if (!top.empty()) { out.push_back({top, stage}); }
    for (auto it = fs::recursive_directory_iterator(stage, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        const std::string rel = it->path().lexically_relative(stage).generic_string();
        out.push_back({top.empty() ? rel : top + "/" + rel, it->path()});
    }
    std::sort(out.begin(), out.end(),
              [](const detail::ArchiveEntry& a, const detail::ArchiveEntry& b) { return a.rel < b.rel; });
    return out;
}

// A name or version becomes part of file names and URLs.
bool plainWord(const std::string& s) {
    if (s.empty() || s[0] == '.' || s[0] == '-') { return false; }
    return s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == std::string::npos;
}

// ── aiml package ──────────────────────────────────────────────────────────

bool fillStage(const fs::path& project, const fs::path& stage, const detail::Manifest& man,
               const std::string& version, size_t& bundled, std::string& err) {
    std::error_code ec;
    const fs::perms data = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read;
    const fs::perms exec = data | fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    std::map<std::string, fs::path> sources;         // target → source, every file once
    auto place = [&](const fs::path& from, const std::string& rel, fs::perms mode) {
        const auto claim = sources.emplace(rel, from);
        if (!claim.second) {
            err = "two files for " + rel + ": " + claim.first->second.string() + " and " + from.string() +
                  " (spec/68 F68-170)";
            return false;
        }
        fs::create_directories((stage / rel).parent_path(), ec);
        return detail::installFile(from, stage / rel, mode, err);
    };
    std::vector<std::string> placed;                 // programs and libraries
    std::vector<fs::path> outputs;
    for (const bool program : {true, false}) {
        for (const std::string& rel : program ? man.programs : man.libraries) {
            const fs::path from = project / rel;
            if (!fs::is_regular_file(from, ec)) {
                err = "aiml.tool.json names " + std::string(program ? "the program '" : "the library '") + rel +
                      "', but there is no " + from.string() + " — build first, `aiml package` only packs (spec/68 F68-170)";
                return false;
            }
            const std::string to = (program ? "bin/" : "lib/") + from.filename().string();
            if (!place(from, to, program ? exec : data)) { return false; }
            placed.push_back(to);
            outputs.push_back(from);
        }
    }
    std::vector<detail::FileEntry> files;
    if (!detail::resolveFiles(project, man, files, err)) { return false; }
    for (const detail::FileEntry& f : files) {
        const bool runs = (fs::status(f.from, ec).permissions() & fs::perms::owner_exec) != fs::perms::none;
        if (!place(f.from, f.rel, runs ? exec : data)) { return false; }
    }
    if (!man.package.empty()) {
        const fs::path from = (project / man.package).lexically_normal();
        if (!fs::is_directory(from, ec)) {
            err = "aiml.tool.json names the package directory '" + man.package + "', but there is no " + from.string();
            return false;
        }
        if (!detail::copyPackage(from, stage / "lib" / "aiml" / man.name, outputs, err)) { return false; }
    }

    // F68-173: the licence files of every configuration, at the top of the package.
    std::vector<std::string> configs = man.configs;
    if (configs.empty() && fs::is_regular_file(project / "exodus.json", ec)) { configs.emplace_back("exodus.json"); }
    std::vector<std::string> payloads;
    for (const std::string& cfg : configs) {
        std::string license;
        if (!build::packageInputs((project / cfg).string(), license, payloads, err)) { return false; }
        if (license.empty()) { continue; }
        const fs::path from = project / license;
        if (!fs::is_regular_file(from, ec)) {
            err = cfg + " names the license_file '" + license + "', but there is no " + from.string() + " (spec/68 F68-173)";
            return false;
        }
        const std::string to = from.filename().string();
        const auto have = sources.find(to);
        if (have != sources.end()) {
            if (sha256File(have->second.string()) == sha256File(from.string())) { continue; }
            err = "two different licence files named " + to + ": " + have->second.string() + " and " + from.string() +
                  " (spec/68 F68-173)";
            return false;
        }
        if (!place(from, to, data)) { return false; }
    }

    const std::string stamp = "lib/" + man.name + ".version";
    if (sources.count(stamp) != 0) { err = stamp + " is written by `aiml package` (spec/68 F68-170)"; return false; }
    fs::create_directories(stage / "lib", ec);
    if (!detail::writeText(stage / stamp, version + "\n", err)) { return false; }
    if (!bundleLibraries(stage, placed, payloads, bundled, err)) { return false; }
    // Modes do not depend on the umask of whoever packs.
    fs::permissions(stage, exec, ec);
    for (auto it = fs::recursive_directory_iterator(stage, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code pec;
        if (it->is_symlink(pec)) { continue; }
        const bool runs = it->is_directory(pec) || (it->status(pec).permissions() & fs::perms::owner_exec) != fs::perms::none;
        fs::permissions(it->path(), runs ? exec : data, pec);
    }
    return true;
}

int32_t cmdPackage(const std::string& versionArg, const std::string& outArg) {
    std::error_code ec;
    const fs::path project = fs::current_path(ec);
    detail::Manifest man;
    std::string err;
    if (!detail::readManifest(project, man, err)) { return fail(err); }
    const std::string version = versionArg.empty() ? man.version : versionArg;
    if (version.empty()) { return fail("no --version and no \"version\" in aiml.tool.json (spec/68 F68-170)"); }
    if (!plainWord(version)) { return fail("'" + version + "' is no version: letters, digits, '.', '_' and '-'"); }
    if (!plainWord(man.name)) { return fail("the name '" + man.name + "' cannot be part of a file name"); }

    const std::string top = man.name + "-" + version + "-linux-" + arch();
    fs::path out = outArg.empty() ? project / "out" / "dist" / (top + ".tar.gz") : fs::absolute(outArg, ec);
    const fs::path work = detail::scratchDir("package");
    fs::remove_all(work, ec);
    const fs::path stage = work / "stage";
    fs::create_directories(stage, ec);
    if (ec) { return fail("cannot make " + stage.string() + ": " + ec.message()); }
    fs::create_directories(out.parent_path(), ec);

    size_t bundled = 0;
    const fs::path made = work / "package.tar.gz";
    bool ok = fillStage(project, stage, man, version, bundled, err);
    const std::vector<detail::ArchiveEntry> entries = ok ? entriesOf(stage, top) : std::vector<detail::ArchiveEntry>();
    ok = ok && detail::writeTarGz(entries, made, err);
    const std::string hex = ok ? sha256File(made.string()) : std::string();
    const fs::perms data = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read;
    ok = ok && detail::installFile(made, out, data, err) &&
         detail::writeText(out.string() + ".sha256", hex + "  " + out.filename().string() + "\n", err);
    fs::remove_all(work, ec);
    if (!ok) { return fail(err); }
    std::cout << "packed " << man.name << " " << version << " (" << entries.size() << " entries, " << bundled
              << " bundled libraries, " << fs::file_size(out, ec) << " bytes, sha256:" << hex << ")\n  "
              << out.string() << std::endl;
    return 0;
}

// ── aiml package publish ──────────────────────────────────────────────────

int32_t cmdPublishPackage(const std::string& fileArg, const std::string& kontorArg, std::vector<std::string> tags,
                          bool overwrite) {
    std::error_code ec;
    std::string err;
    const std::string root = detail::activeRoot();
    if (!root.empty() && !detail::useKontorEnv(root, err)) { return fail(err); }
    const std::string base = detail::kontorUrl(kontorArg);
    if (base.empty()) { return fail("publish needs a target: --kontor <url>, or a kontor.env in the venv (spec/68 F68-175)"); }
    if (detail::kontorToken().empty()) {
        return fail("publish needs a kontor token with the role writer: $KONTOR_TOKEN, or kontor.env (spec/68 F68-175)");
    }
    const fs::path file = fs::absolute(fileArg, ec);
    if (!fs::is_regular_file(file, ec)) { return fail(fileArg + ": no such file"); }

    const fs::path work = detail::scratchDir("package_publish");
    struct Cleanup {
        fs::path dir;
        explicit Cleanup(fs::path d) : dir(std::move(d)) {}
        Cleanup(const Cleanup&) = delete;
        Cleanup& operator=(const Cleanup&) = delete;
        Cleanup(Cleanup&&) = delete;
        Cleanup& operator=(Cleanup&&) = delete;
        ~Cleanup() { std::error_code e; fs::remove_all(dir, e); }
    } const cleanup(work);
    fs::path tree;
    std::string hex;
    if (!detail::unpackPackage(file, work / "tree", tree, hex, err)) { return fail(err); }

    // F68-175: name and version are the package's own, as `aiml package` wrote them.
    std::string name;
    std::string version;
    const std::string dir = tree.filename().string();
    for (const auto& ent : fs::directory_iterator(tree / "lib", ec)) {
        if (ent.path().extension() != ".version") { continue; }
        const std::string n = ent.path().stem().string();
        const std::string v = detail::firstLine(ent.path());
        if (dir == n + "-" + v + "-linux-" + arch()) { name = n; version = v; }
    }
    if (name.empty()) { return fail(file.string() + " was not made by `aiml package` (spec/68 F68-175)"); }
    if (fs::exists(tree / "kontor.env", ec)) { return fail(file.string() + " holds a kontor.env — not sent (spec/68 F68-182)"); }
    if (tags.empty()) { tags.push_back(version); }
    for (const std::string& t : tags) {
        if (!plainWord(t) || t.size() > 128) { return fail("'" + t + "' is no tag"); }
    }

    // The form both stores keep: the tree without its top directory; aiml's is a venv, and
    // the marker in `env` says so (F68-20).
    if (name == "aiml") {
        if (!detail::writeText(tree / "env", "# aiml venv\n", err)) { return fail(err); }
    }
    const fs::path flat = work / "flat.tar.gz";
    if (!detail::writeTarGz(entriesOf(tree, ""), flat, err)) { return fail(err); }
    const std::string sum = sha256File(flat.string());
    const std::string leaf = "/" + name + "-" + arch() + "-linux.tar.gz";

    // A published version is not replaced (F68-73); any other tag is a pointer and moves.
    if (!overwrite && std::find(tags.begin(), tags.end(), version) != tags.end()) {
        for (const std::string& url : {base + "/generic/" + name + "/" + version + leaf,
                                       base + "/v2/" + name + "/manifests/" + version}) {
            int32_t status = 0;
            std::string body;
            if (!detail::httpCall("HEAD", url, {}, {}, status, body, err,
                                  {{"Accept", "application/vnd.oci.image.manifest.v1+json"}}, 120000)) {
                return fail(err);
            }
            if (status == 200) {
                return fail(name + " " + version + " is already in kontor at " + base +
                            " — a published version is not replaced; take a new version, or --overwrite (spec/68 F68-175)");
            }
            // Anything but "not there" leaves open whether it is.
            if (status != 404) { return fail(url + ": HTTP " + std::to_string(status) + " — nothing sent"); }
        }
    }
    // The image first: `update --kontor` asks for it first too.
    const int32_t rc = detail::publishOci(tree, base, tags, name);
    if (rc != 0) { return rc; }
    for (const std::string& t : tags) {
        const std::string url = base + "/generic/" + name + "/" + t + leaf;
        int32_t status = 0;
        std::string body;
        if (!detail::httpCall("PUT", url, flat, {}, status, body, err, {{"X-Checksum-Sha256", sum}}, 1800000)) {
            return fail(err);
        }
        if (status != 200 && status != 201) {
            return fail(url + ": HTTP " + std::to_string(status) + " — " + detail::kontorMessage(body));
        }
        std::cout << "stored generic/" << name << "/" << t << leaf << " (" << fs::file_size(flat, ec) << " bytes, sha256:"
                  << sum << ")" << std::endl;
    }
    std::cout << "published " << name << " " << version << " → " << base << std::endl;
    return 0;
}

}  // namespace

int32_t packageCommand(int32_t argc, char** argv) {
    std::string version;
    std::string out;
    std::string file;
    std::string kontor;
    std::vector<std::string> tags;
    bool overwrite = false;
    const bool publish = argc > 0 && std::string(argv[0]) == "publish";
    for (int32_t i = publish ? 1 : 0; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool more = i + 1 < argc;
        if (!publish && arg == "--version" && more) { ++i; version = argv[i]; }
        else if (!publish && (arg == "-o" || arg == "--output") && more) { ++i; out = argv[i]; }
        else if (publish && arg == "--kontor" && more) { ++i; kontor = argv[i]; }
        else if (publish && arg == "--tag" && more) { ++i; tags.emplace_back(argv[i]); }
        else if (publish && arg == "--overwrite") { overwrite = true; }
        else if (publish && file.empty() && !arg.empty() && arg[0] != '-') { file = arg; }
        else { return usage(); }
    }
    if (publish) { return file.empty() ? usage() : cmdPublishPackage(file, kontor, tags, overwrite); }
    return cmdPackage(version, out);
}

}  // namespace venv
}  // namespace aiml
