// import_facts.cpp — see import_facts.h (spec/68 F68-196).
#include "import_facts.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace aiml {
namespace {

// Both directions walk the fields through the same `each…` functions, so writer and
// reader cannot disagree about the order.
struct Writer {
    std::string out;
    template <typename T> void raw(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        out.append(reinterpret_cast<const char*>(&v), sizeof(T));
    }
    void item(const std::string& s) { raw(static_cast<uint64_t>(s.size())); out += s; }
};

struct Reader {
    const std::string& in;
    size_t at = 0;
    bool ok = true;
    template <typename T> void raw(T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (!ok || in.size() - at < sizeof(T)) { ok = false; return; }
        std::memcpy(&v, in.data() + at, sizeof(T));
        at += sizeof(T);
    }
    void item(std::string& s) {
        uint64_t n = 0;
        raw(n);
        if (!ok || in.size() - at < n) { ok = false; return; }
        s.assign(in, at, n);
        at += n;
    }
};

template <typename IO, typename C> void eachChild(IO& io, C& c) {
    io.item(c.loc); io.item(c.name); io.item(c.type);
    io.raw(c.pos_x); io.raw(c.pos_y); io.raw(c.width); io.raw(c.height); io.raw(c.visible);
}

void put(Writer& w, const std::string& s) { w.item(s); }
void get(Reader& r, std::string& s) { r.item(s); }

template <typename C> void putAll(Writer& w, const C& items);
template <typename T> void getAll(Reader& r, std::vector<T>& items);
void getAll(Reader& r, std::set<std::string>& items);

void put(Writer& w, const prefab::ChildMeta& c) { eachChild(w, c); }
void get(Reader& r, prefab::ChildMeta& c) { eachChild(r, c); }

template <typename IO, typename M> void eachMeta(IO& io, M& m) {
    io.item(m.loc); io.raw(m.width); io.raw(m.height); io.raw(m.inputTransparent); io.raw(m.draggable);
}
void put(Writer& w, const prefab::Meta& m) { eachMeta(w, m); putAll(w, m.children); }
void get(Reader& r, prefab::Meta& m) { eachMeta(r, m); getAll(r, m.children); }

void put(Writer& w, const std::set<std::string>& s) { putAll(w, s); }
void get(Reader& r, std::set<std::string>& s) { getAll(r, s); }

template <typename V> void put(Writer& w, const std::pair<const std::string, V>& kv) {
    w.item(kv.first);
    put(w, kv.second);
}

template <typename C> void putAll(Writer& w, const C& items) {
    w.raw(static_cast<uint64_t>(items.size()));
    for (const auto& i : items) { put(w, i); }
}

template <typename T> void getAll(Reader& r, std::vector<T>& items) {
    uint64_t n = 0;
    r.raw(n);
    for (uint64_t i = 0; r.ok && i < n; ++i) { T v; get(r, v); items.push_back(std::move(v)); }
}
void getAll(Reader& r, std::set<std::string>& items) {
    uint64_t n = 0;
    r.raw(n);
    for (uint64_t i = 0; r.ok && i < n; ++i) { std::string v; get(r, v); items.insert(std::move(v)); }
}
template <typename V> void getAll(Reader& r, std::map<std::string, V>& items) {
    uint64_t n = 0;
    r.raw(n);
    for (uint64_t i = 0; r.ok && i < n; ++i) {
        std::string k;
        V v;
        get(r, k);
        get(r, v);
        items.emplace(std::move(k), std::move(v));
    }
}

// Every field of ImportFacts, once, for packing, unpacking and merging.
template <typename Facts, typename F> void eachField(Facts& f, F&& fn) {
    fn(f.linkedObjects);           fn(f.importedSourceFiles);
    fn(f.allPrefabDecls);          fn(f.allPrefabMeta);
    fn(f.allPrefabInstMethods);    fn(f.allPrefabDynamicChild);
    fn(f.allPrefabVisibleManaged); fn(f.allPrefabUses);
    fn(f.allServiceDecls);         fn(f.allServiceUses);
    fn(f.allEnumDeclMembers);      fn(f.allEnumUsedMembers);
    fn(f.allEnumDeclLoc);
}

void mergeList(std::vector<std::string>& into, const std::vector<std::string>& from) {
    for (const std::string& s : from) {
        if (std::find(into.begin(), into.end(), s) == into.end()) { into.push_back(s); }
    }
}
void mergeSets(std::map<std::string, std::set<std::string>>& into,
               const std::map<std::string, std::set<std::string>>& from) {
    for (const auto& kv : from) { into[kv.first].insert(kv.second.begin(), kv.second.end()); }
}

}  // namespace

void ImportFacts::mergeFacts(const ImportFacts& other) {
    mergeList(linkedObjects, other.linkedObjects);
    mergeList(importedSourceFiles, other.importedSourceFiles);
    allPrefabDecls.insert(other.allPrefabDecls.begin(), other.allPrefabDecls.end());   // name -> file
    allPrefabMeta.insert(other.allPrefabMeta.begin(), other.allPrefabMeta.end());
    mergeSets(allPrefabInstMethods, other.allPrefabInstMethods);
    allPrefabDynamicChild.insert(other.allPrefabDynamicChild.begin(), other.allPrefabDynamicChild.end());
    mergeSets(allPrefabVisibleManaged, other.allPrefabVisibleManaged);
    allPrefabUses.insert(other.allPrefabUses.begin(), other.allPrefabUses.end());
    allServiceDecls.insert(other.allServiceDecls.begin(), other.allServiceDecls.end());
    allServiceUses.insert(other.allServiceUses.begin(), other.allServiceUses.end());
    mergeSets(allEnumDeclMembers, other.allEnumDeclMembers);
    mergeSets(allEnumUsedMembers, other.allEnumUsedMembers);
    allEnumDeclLoc.insert(other.allEnumDeclLoc.begin(), other.allEnumDeclLoc.end());
}

std::string ImportFacts::packFacts() const {
    Writer w;
    eachField(*this, [&w](const auto& field) { putAll(w, field); });
    return w.out;
}

bool ImportFacts::unpackFacts(const std::string& bytes) {
    *this = ImportFacts{};
    Reader r{bytes};
    eachField(*this, [&r](auto& field) { getAll(r, field); });
    return r.ok && r.at == bytes.size();
}

}  // namespace aiml
