#include "src/sys/asset_runtime.h"
#include <cassert>
#include <iostream>
// Standalone map test: GL ownership is deliberately outside this harness.
static int disowns=0;
extern "C" void aiml_gl_texture_disown(void*) { ++disowns; }
int main() {
    int a=1,b=2;
    auto before=aiml_asset_texture_cache_count();
    aiml_asset_register_texture(nullptr,&a);
    aiml_asset_register_texture("@art:null",nullptr);
    assert(aiml_asset_texture_cache_count()==before && disowns==0);
    aiml_asset_register_texture("@art:a",&a);
    assert(aiml_asset_has_texture("@art:a")==1);
    assert(aiml_asset_texture_cache_count()==before+1);
    aiml_asset_register_texture("@art:a",&a);
    assert(aiml_asset_texture_cache_count()==before+1);
    aiml_asset_register_texture("@art:b",&b);
    assert(aiml_asset_texture_cache_count()==before+2);
    assert(aiml_asset_has_texture("@art:missing")==0);
    std::cout << "PASS: asset cache count (stubbed GL ownership)" << std::endl;
}
