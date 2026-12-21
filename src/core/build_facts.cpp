// build_facts.cpp — the whole-build checks (spec/44_8 tiers 3 and 4, spec/66 §5.6,
// spec/49 unused enumerators) and the facts they run on, as a file (spec/68 F68-196).
//
// A compile that brings its imports in as sub-compilers merges their facts up through
// resolveImport().  `aiml build` compiles every import as a unit of its own, in its own
// process: each unit writes its facts next to its object (writeBuildFacts), and one
// `aiml --build-facts=<list>` run merges them (mergeBuildFacts) and checks the whole
// build — the same checks, on the same sets, as the single-process compile.
#include "../../compiler.h"
#include "../../logger.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>

#include <yaml-cpp/yaml.h>

namespace {

void emitSet(YAML::Emitter& em, const std::set<std::string>& s) {
    em << YAML::BeginSeq;
    for (const std::string& v : s) { em << v; }
    em << YAML::EndSeq;
}

void emitStrMap(YAML::Emitter& em, const std::map<std::string, std::string>& m) {
    em << YAML::BeginMap;
    for (const auto& kv : m) { em << YAML::Key << kv.first << YAML::Value << kv.second; }
    em << YAML::EndMap;
}

void emitSetMap(YAML::Emitter& em, const std::map<std::string, std::set<std::string>>& m) {
    em << YAML::BeginMap;
    for (const auto& kv : m) {
        em << YAML::Key << kv.first << YAML::Value;
        emitSet(em, kv.second);
    }
    em << YAML::EndMap;
}

// Maps keep the entry that was there first (as emplace in resolveImport), sets join.
void readSet(const YAML::Node& n, std::set<std::string>& into) {
    if (!n || !n.IsSequence()) { return; }
    for (const auto& v : n) { into.insert(v.as<std::string>()); }
}

void readStrMap(const YAML::Node& n, std::map<std::string, std::string>& into) {
    if (!n || !n.IsMap()) { return; }
    for (const auto& kv : n) { into.emplace(kv.first.as<std::string>(), kv.second.as<std::string>()); }
}

void readSetMap(const YAML::Node& n, std::map<std::string, std::set<std::string>>& into) {
    if (!n || !n.IsMap()) { return; }
    for (const auto& kv : n) { readSet(kv.second, into[kv.first.as<std::string>()]); }
}

}  // namespace

bool AIMLCompiler::writeBuildFacts(const std::string& path) const {
    YAML::Emitter em;
    em.SetFloatPrecision(9);
    em << YAML::BeginMap;
    em << YAML::Key << "prefab_decls" << YAML::Value;
    emitStrMap(em, allPrefabDecls);
    em << YAML::Key << "prefab_meta" << YAML::Value << YAML::BeginMap;
    for (const auto& kv : allPrefabMeta) {
        const aiml::prefab::Meta& m = kv.second;
        em << YAML::Key << kv.first << YAML::Value << YAML::BeginMap;
        em << YAML::Key << "loc" << YAML::Value << m.loc;
        em << YAML::Key << "width" << YAML::Value << m.width;
        em << YAML::Key << "height" << YAML::Value << m.height;
        em << YAML::Key << "input_transparent" << YAML::Value << m.inputTransparent;
        em << YAML::Key << "draggable" << YAML::Value << m.draggable;
        em << YAML::Key << "children" << YAML::Value << YAML::BeginSeq;
        for (const aiml::prefab::ChildMeta& c : m.children) {
            em << YAML::BeginMap;
            em << YAML::Key << "loc" << YAML::Value << c.loc;
            em << YAML::Key << "name" << YAML::Value << c.name;
            em << YAML::Key << "type" << YAML::Value << c.type;
            em << YAML::Key << "pos_x" << YAML::Value << c.pos_x;
            em << YAML::Key << "pos_y" << YAML::Value << c.pos_y;
            em << YAML::Key << "width" << YAML::Value << c.width;
            em << YAML::Key << "height" << YAML::Value << c.height;
            em << YAML::Key << "visible" << YAML::Value << c.visible;
            em << YAML::EndMap;
        }
        em << YAML::EndSeq << YAML::EndMap;
    }
    em << YAML::EndMap;
    em << YAML::Key << "prefab_inst_methods" << YAML::Value;
    emitSetMap(em, allPrefabInstMethods);
    em << YAML::Key << "prefab_dynamic_child" << YAML::Value;
    emitSet(em, allPrefabDynamicChild);
    em << YAML::Key << "prefab_visible_managed" << YAML::Value;
    emitSetMap(em, allPrefabVisibleManaged);
    em << YAML::Key << "prefab_uses" << YAML::Value;
    emitSet(em, allPrefabUses);
    em << YAML::Key << "service_decls" << YAML::Value;
    emitStrMap(em, allServiceDecls);
    em << YAML::Key << "service_uses" << YAML::Value;
    emitSet(em, allServiceUses);
    em << YAML::Key << "enum_decl_members" << YAML::Value;
    emitSetMap(em, allEnumDeclMembers);
    em << YAML::Key << "enum_used_members" << YAML::Value;
    emitSetMap(em, allEnumUsedMembers);
    em << YAML::Key << "enum_decl_loc" << YAML::Value;
    emitStrMap(em, allEnumDeclLoc);
    em << YAML::EndMap;
    if (!em.good()) { return false; }
    // Written beside and renamed: a unit that runs while another reads never shows half a file.
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) { return false; }
        out << em.c_str() << "\n";
        if (!out) { return false; }
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool AIMLCompiler::mergeBuildFacts(const std::string& path, std::string& err) {
    try {
        const YAML::Node d = YAML::LoadFile(path);
        if (!d.IsMap()) {
            err = path + ": not a facts file";
            return false;
        }
        readStrMap(d["prefab_decls"], allPrefabDecls);
        const YAML::Node meta = d["prefab_meta"];
        if (meta && meta.IsMap()) {
            for (const auto& kv : meta) {
                const std::string name = kv.first.as<std::string>();
                if (allPrefabMeta.count(name) != 0) { continue; }
                const YAML::Node& n = kv.second;
                aiml::prefab::Meta m;
                m.loc = n["loc"].as<std::string>("");
                m.width = n["width"].as<float32_t>(0.0F);
                m.height = n["height"].as<float32_t>(0.0F);
                m.inputTransparent = n["input_transparent"].as<bool>(false);
                m.draggable = n["draggable"].as<bool>(false);
                const YAML::Node ch = n["children"];
                if (ch && ch.IsSequence()) {
                    for (const auto& cn : ch) {
                        aiml::prefab::ChildMeta c;
                        c.loc = cn["loc"].as<std::string>("");
                        c.name = cn["name"].as<std::string>("");
                        c.type = cn["type"].as<std::string>("");
                        c.pos_x = cn["pos_x"].as<float32_t>(0.0F);
                        c.pos_y = cn["pos_y"].as<float32_t>(0.0F);
                        c.width = cn["width"].as<float32_t>(0.0F);
                        c.height = cn["height"].as<float32_t>(0.0F);
                        c.visible = cn["visible"].as<bool>(true);
                        m.children.push_back(c);
                    }
                }
                allPrefabMeta.emplace(name, m);
            }
        }
        readSetMap(d["prefab_inst_methods"], allPrefabInstMethods);
        readSet(d["prefab_dynamic_child"], allPrefabDynamicChild);
        readSetMap(d["prefab_visible_managed"], allPrefabVisibleManaged);
        readSet(d["prefab_uses"], allPrefabUses);
        readStrMap(d["service_decls"], allServiceDecls);
        readSet(d["service_uses"], allServiceUses);
        readSetMap(d["enum_decl_members"], allEnumDeclMembers);
        readSetMap(d["enum_used_members"], allEnumUsedMembers);
        readStrMap(d["enum_decl_loc"], allEnumDeclLoc);
    } catch (const std::exception& e) {
        err = path + ": " + e.what();
        return false;
    }
    return true;
}

// Warn once, at the top-level entry, on what the whole build declares and never uses.
// Called only with a complete use-set: a real object/exe build compiles every import
// fresh, a lone file has no imports, and a per-unit build has every unit's facts.
void AIMLCompiler::runWholeBuildChecks() {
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
