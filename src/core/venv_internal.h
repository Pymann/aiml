// venv_internal.h — what venv.cpp shares with package.cpp (spec/68 §15) and service.cpp
// (spec/68 §16).  Not for anybody else: the commands themselves are in venv.h.
#pragma once
#include <stdint.h>

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace aiml {
namespace venv {
namespace detail {

// What a repository declares in aiml.tool.json (F68-54).
struct Manifest {
    std::string name;
    std::string version;
    std::string package;
    std::vector<std::string> programs;
    std::vector<std::string> libraries;
    std::vector<std::string> configs;   // empty: `build --all` (F68-53)
    // F68-54a: other files, `from` (repository) → `to` (venv)
    std::vector<std::pair<std::string, std::string>> files;
    std::string services;               // F68-190: the `service` object as JSON, "" without one
};

// One file that `files` names, directories and patterns resolved (F68-54a).
struct FileEntry {
    std::filesystem::path from;   // absolute
    std::string rel;              // relative to the venv, or to a package's root
};

// One entry of an archive: `rel` inside it, read from `src`.
struct ArchiveEntry {
    std::string rel;
    std::filesystem::path src;
};

bool readManifest(const std::filesystem::path& root, Manifest& man, std::string& err);
bool resolveFiles(const std::filesystem::path& srcDir, const Manifest& man, std::vector<FileEntry>& out,
                  std::string& err);
bool installFile(const std::filesystem::path& src, const std::filesystem::path& dst,
                 std::filesystem::perms mode, std::string& err);
bool writeText(const std::filesystem::path& dst, const std::string& text, std::string& err);
bool copyPackage(const std::filesystem::path& from, const std::filesystem::path& to,
                 const std::vector<std::filesystem::path>& skipPaths, std::string& err);
bool writeTarGz(const std::vector<ArchiveEntry>& entries, const std::filesystem::path& file, std::string& err);
// The one directory of <name>-<version>-linux-<arch>/ or the tree itself; false with `err` set
// when `archive` is no readable tar.gz.  With a `.sha256` next to it, that is checked (F68-174).
bool unpackPackage(const std::filesystem::path& archive, const std::filesystem::path& tree,
                   std::filesystem::path& top, std::string& hex, std::string& err);
std::string firstLine(const std::filesystem::path& file);

// The venv the command works on: $AIML_VENV, else the one this aiml lies in, else "".
std::string activeRoot();
// F68-180: reads <root>/kontor.env.  false: it is there and unusable (`err`).
bool useKontorEnv(const std::filesystem::path& root, std::string& err);
// The kontor to talk to: kontor.env's, else `given` (F68-181).
std::string kontorUrl(const std::string& given);
std::string kontorToken();
std::string kontorMessage(const std::string& body);
bool httpCall(const std::string& method, const std::string& url, const std::filesystem::path& bodyFile,
              const std::filesystem::path& toFile, int32_t& status, std::string& body, std::string& err,
              const std::vector<std::pair<std::string, std::string>>& headers, int32_t timeoutMs);
int32_t publishOci(const std::filesystem::path& root, const std::string& url,
                   const std::vector<std::string>& tags, const std::string& repo);
std::filesystem::path scratchDir(const std::string& name);

}  // namespace detail

// `aiml venv service …` (spec/68 §16), args after "service".
int32_t serviceCommand(const std::filesystem::path& root, const std::vector<std::string>& args);
// The services a manifest declares are well-formed (F68-190); false with `err` set.
bool checkServices(const std::string& json, std::string& err);
std::filesystem::path serviceFile(const std::filesystem::path& root, const std::string& project);

}  // namespace venv
}  // namespace aiml
