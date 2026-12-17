#include "src/sys/asset_lease_runtime.h"
#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_set>
#include "src/core/asset_scanner.h"

// Scanner fixture: the real bundled scanner is separately tested by AIML.
AIML::AssetScanner& AIML::AssetScanner::instance() { static AssetScanner scanner; return scanner; }
const char* AIML::AssetScanner::lookup_abs_path(AssetKind kind, const std::string& stem) const {
    return kind == AssetKind::Texture && stem == "bundled" ? "generated/a.png" : nullptr;
}

struct Texture { std::string path; };
static uint64_t context_key=77;
static int loads=0, destroys=0, binds=0;
static std::unordered_set<void*> live;
extern "C" uint64_t aiml_gl_cache_context() { return context_key; }
extern "C" void* aiml_gl_load_texture(const char* path) {
    auto* tex=new Texture{path}; ++loads; live.insert(tex); return tex;
}
extern "C" void aiml_gl_cache_texture_destroy(void* texture) {
    assert(live.erase(texture)==1); ++destroys; delete static_cast<Texture*>(texture);
}
extern "C" int64_t aiml_gl_cache_texture_bytes(void* texture) {
    assert(live.count(texture)==1); return 1024;
}
extern "C" void aiml_gl_bind_texture(void* texture,int32_t slot) {
    assert(live.count(texture)==1 && slot>=0); ++binds;
}

int main() {
    auto a=aiml_asset_lease_acquire_path("generated/a.png");
    auto alias=aiml_asset_lease_acquire_path("generated/a.png");
    assert(a>0 && alias>a && loads==1 && aiml_asset_lease_cache_bytes()==1024);
    assert(aiml_asset_lease_cache_close()==-1);
    assert(aiml_asset_lease_release(a)==0 && aiml_asset_lease_release(a)==-1);
    assert(aiml_asset_lease_evict(0,0)==0 && destroys==0);
    std::thread wrong([&]{
        assert(aiml_asset_lease_release(alias)==-1);
        assert(aiml_asset_lease_acquire_path("generated/wrong.png")==0);
    });
    wrong.join();
    context_key=88;
    assert(aiml_asset_lease_cache_entries()==-1);
    assert(aiml_asset_lease_release(alias)==-1);
    context_key=77;
    assert(aiml_asset_lease_bind(alias,0)==0 && binds==1);
    assert(aiml_asset_lease_release(alias)==0);
    auto b=aiml_asset_lease_acquire_path("generated/b.png");
    auto c=aiml_asset_lease_acquire_path("generated/c.png");
    assert(aiml_asset_lease_bind(b,0)==0);
    assert(aiml_asset_lease_release(b)==0 && aiml_asset_lease_release(c)==0);
    assert(aiml_asset_lease_evict(1024,INT64_MAX)==2);
    assert(aiml_asset_lease_cache_entries()==1 && destroys==2);
    const int old_loads=loads;
    auto b2=aiml_asset_lease_acquire_path("generated/b.png");
    assert(b2>c && loads==old_loads);
    assert(aiml_asset_lease_release(b2)==0);
    auto c2=aiml_asset_lease_acquire_path("generated/c.png");
    assert(c2>b2 && loads==old_loads+1);
    assert(aiml_asset_lease_release(c2)==0);
    // Repeated zone changes admit one texture and evict all unpinned objects.
    for(int i=0;i<100;++i) {
        auto path=std::string("zone/")+std::to_string(i)+".png";
        auto token=aiml_asset_lease_acquire_path(path.c_str());
        assert(token>0 && aiml_asset_lease_bind(token,0)==0);
        assert(aiml_asset_lease_release(token)==0);
        assert(aiml_asset_lease_evict(1024,INT64_MAX)>=0);
        assert(aiml_asset_lease_cache_bytes()<=1024);
    }
    assert(aiml_asset_lease_cache_close()==0 && live.empty() && loads==destroys);
    // Independent render-owner pin, even after the caller releases its lease.
    auto sprite=aiml_asset_lease_acquire_path("generated/sprite.png");
    auto owner=aiml_asset_lease_retain_texture(sprite);
    assert(owner && live.count(owner.get())==1);
    auto copied=owner;
    assert(aiml_asset_lease_release(sprite)==0);
    assert(!aiml_asset_lease_retain_texture(sprite));
    assert(aiml_asset_lease_evict(0,0)==0);
    assert(aiml_asset_lease_cache_close()==-1);
    owner.reset();
    assert(aiml_asset_lease_evict(0,0)==0);
    // Releasing an internal render pin is CPU-only; no GL context is required.
    std::thread cleanup([pin=std::move(copied)]() mutable { pin.reset(); });
    cleanup.join();
    assert(aiml_asset_lease_evict(0,0)==1);
    assert(aiml_asset_lease_cache_close()==0 && live.empty() && loads==destroys);
    context_key=0;
    auto headless=aiml_asset_lease_acquire_path("fixture.png");
    assert(headless>c2 && aiml_asset_lease_bind(headless,0)==-1);
    assert(aiml_asset_lease_release(headless)==0 && aiml_asset_lease_cache_close()==0);
    assert(live.empty() && loads==destroys);
    // Runtime-generated file mappings survive eviction and cache close.
    context_key=77;
    assert(aiml_asset_lease_register_path(nullptr, "generated/a.png")==-1);
    assert(aiml_asset_lease_register_path("invalid", "")==-1);
    assert(aiml_asset_lease_register_path("art", "generated/a.png")==0);
    assert(aiml_asset_lease_register_path("alias", "./generated/a.png")==0);
    auto mapped=aiml_asset_lease_acquire("art");
    auto mapped_alias=aiml_asset_lease_acquire("alias");
    auto bundled=aiml_asset_lease_acquire("bundled");
    assert(mapped>0 && mapped_alias>mapped && bundled>mapped_alias);
    assert(aiml_asset_lease_cache_entries()==1);
    auto old_pin=aiml_asset_lease_retain_texture(mapped);
    assert(old_pin);
    assert(aiml_asset_lease_register_path("art", "generated/b.png")==0);
    auto successor=aiml_asset_lease_acquire("art");
    assert(successor>bundled && aiml_asset_lease_cache_entries()==2);
    auto new_pin=aiml_asset_lease_retain_texture(successor);
    assert(new_pin && old_pin.get()!=new_pin.get());
    assert(aiml_asset_lease_unregister_path("alias")==0);
    assert(aiml_asset_lease_acquire("alias")==0);
    assert(aiml_asset_lease_unregister_path("alias")==-1);
    assert(aiml_asset_lease_release(mapped)==0);
    assert(aiml_asset_lease_release(mapped_alias)==0);
    assert(aiml_asset_lease_release(bundled)==0);
    assert(aiml_asset_lease_release(successor)==0);
    new_pin.reset();
    assert(aiml_asset_lease_evict(0,0)==1 && live.count(old_pin.get())==1);
    old_pin.reset();
    assert(aiml_asset_lease_cache_close()==0);
    auto restored=aiml_asset_lease_acquire("art");
    assert(restored>successor && aiml_asset_lease_release(restored)==0);
    assert(aiml_asset_lease_unregister_path("art")==0);
    assert(aiml_asset_lease_cache_close()==0 && live.empty() && loads==destroys);
    std::cout << "PASS managed texture leases: aliases, context, LRU, reload, bounded zones\n";
}
