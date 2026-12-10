// spec/74 — see asset_use_check.h.
#include "asset_use_check.h"
#include "ast_nodes.h"
#include "asset_scanner.h"
#include "../../logger.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace AIML { namespace AST {

void checkUsesAssets(const FunctionDecl& func) {
    if (func.assetUses.empty()) { return; }
    AssetScanner& sc = AssetScanner::instance();
    for (const auto& u : func.assetUses) {
        const std::string where = "uses_assets on '" + func.name + "': ";
        const AssetKind kind = AssetScanner::kind_from_name(u.kind);
        if (kind == AssetKind::Unknown) {
            LOG_ERROR(where + "unknown asset kind '" + u.kind +
                      "' (texture|audio|shader|font|data|mesh) (spec/74 F74-2)");
            continue;
        }
        std::string abs = sc.resolve_under_root(u.path);
        if (abs.empty()) {
            LOG_ERROR(where + "path '" + u.path +
                      "' does not exist under any asset root (spec/74 F74-10)");
            continue;
        }
        std::error_code ec;
        if (fs::is_directory(abs, ec)) {
            // Folder form (F74-3/4): at least one asset of the kind must be present (F74-4a).
            bool any = false;
            const fs::recursive_directory_iterator end;
            for (fs::recursive_directory_iterator it(abs, ec); it != end; it.increment(ec)) {
                if (it->is_regular_file(ec) &&
                    AssetScanner::classify(it->path().filename().string()) == kind) { any = true; break; }
            }
            if (!any)
                LOG_ERROR(where + "folder '" + u.path + "' holds no " +
                          AssetScanner::kind_name(kind) + " asset (spec/74 F74-10)");
        } else {
            // Manifest form (F74-5): every listed stem must exist in the kind's store.
            // All missing stems are reported, not just the first (F74-10).
            std::ifstream mf(abs);
            std::string line;
            while (std::getline(mf, line)) {
                const size_t a = line.find_first_not_of(" \t\r\n");
                if (a == std::string::npos) { continue; }
                const size_t b = line.find_last_not_of(" \t\r\n");
                std::string stem = line.substr(a, b - a + 1);
                if (stem.empty() || stem[0] == '#') { continue; }   // blank / comment line
                if (!sc.has_stem(kind, stem))
                    LOG_ERROR(where + "manifest '" + u.path + "' names '" + stem +
                              "', not in the " + AssetScanner::kind_name(kind) +
                              " store (spec/74 F74-10)");
            }
        }
    }
}

} } // namespace AIML::AST
