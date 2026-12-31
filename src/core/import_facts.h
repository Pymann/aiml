// spec/68 F68-196 — what compiling one import tells the module that imports it.
//
// The compiler merges these facts up the import graph; the checks over the whole program
// (dead prefabs, unused services and enum members, the `.d` file) run on the merged set.
// They are a struct of their own because an import compiled in a process of its own
// (import_jobs.h) sends them back as bytes.
#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>

#include "prefab_meta.h"

namespace aiml {

struct ImportFacts {
    std::vector<std::string> linkedObjects;
    std::vector<std::string> importedSourceFiles;  // source paths of all imports (for .d file)
    // Tier-3 dead-prefab analysis (spec/44_8): union of all `- prefab:` names
    // declared, and all names instantiated via engine.instantiate("<literal>"),
    // across this module AND every (transitive) import.  Merged up through
    // resolveImport() exactly like importedSourceFiles.  At the top-level
    // (non-library) build, prefabs in allPrefabDecls \ allPrefabUses are warned
    // as declared-but-never-instantiated.
    // Name -> file in which the prefab was declared.  Previously only the names:
    // the warning about a dead prefab therefore could not name a file, and
    // in a build across several files "somewhere" is not a location
    // (spec/49 F49-100).
    std::map<std::string, std::string> allPrefabDecls;
    // Tier 4 (spec/44_8): declarations and the methods called on their instances,
    // merged across all modules -- the same construction as allPrefabDecls.
    std::map<std::string, aiml::prefab::Meta> allPrefabMeta;
    std::map<std::string, std::set<std::string>> allPrefabInstMethods;
    std::set<std::string> allPrefabDynamicChild;
    std::map<std::string, std::set<std::string>> allPrefabVisibleManaged;
    std::set<std::string> allPrefabUses;
    std::map<std::string, std::string> allServiceDecls;  // spec/66 §5.6
    std::set<std::string> allServiceUses;
    // Unused-enumerator analysis (spec/49): union across this module AND every
    // (transitive) import of declared enum members (qualified enum → members),
    // referenced members, and each enum's decl location.  Merged up through
    // resolveImport() like allPrefab*.  At the top-level build, members in
    // allEnumDeclMembers \ allEnumUsedMembers are warned as never-referenced.
    std::map<std::string, std::set<std::string>> allEnumDeclMembers;
    std::map<std::string, std::set<std::string>> allEnumUsedMembers;
    std::map<std::string, std::string>            allEnumDeclLoc;

    // Adds the facts of an import; what is already known stays as it is.
    void mergeFacts(const ImportFacts& other);

    std::string packFacts() const;
    // false when `bytes` is not a complete packFacts() result.
    bool unpackFacts(const std::string& bytes);
};

}  // namespace aiml
