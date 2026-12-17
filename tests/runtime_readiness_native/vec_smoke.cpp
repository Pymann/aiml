#include "src/sys/db_runtime.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>
static std::atomic<bool> check_parallel{false}, serialized{false};
static std::atomic<int> concurrent_hits{0};
// Isolate the native VecStore implementation from managed-string allocation;
// ownership is checked manually in this standalone harness.
extern "C" char* aiml_str_dup(const char* s) {
    // Search result allocation happens while the read lock is held. Two
    // independent queries must both reach this point before either returns.
    if(check_parallel.load()) {
        ++concurrent_hits;
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(concurrent_hits.load()<2 && std::chrono::steady_clock::now()<deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if(concurrent_hits.load()<2) { serialized=true; }
    }
    auto n = std::strlen(s)+1;
    auto* out = static_cast<char*>(std::malloc(n));
    std::memcpy(out,s,n);
    return out;
}
struct List { int32_t size=0,capacity=0; void** data=nullptr; };
struct Result { const char* id; float score; };
static std::vector<std::pair<std::string,float>> read(List& l) {
    std::vector<std::pair<std::string,float>> result;
    for(int i=0;i<l.size;++i) {
        auto* r=static_cast<Result*>(l.data[i]);
        result.emplace_back(r->id,r->score);
        std::free(const_cast<char*>(r->id)); std::free(r);
    }
    std::free(l.data); l={}; return result;
}
int main(int argc, char** argv) {
    assert(argc == 2);
    void* vs=aiml_db_vec_open("native_vec",2);
    assert(aiml_db_vec_open("native_vec",3)==nullptr);
    float v[]={1,0}, other[]={0,1}, neg[]={-1,0};
    aiml_db_vec_set(vs,"z",v,2); aiml_db_vec_set(vs,"a",v,2);
    aiml_db_vec_set(vs,"m",other,2); aiml_db_vec_set(vs,"n",neg,2);
    List l; aiml_db_vec_search_checked(vs,v,2,1,&l);
    auto got=read(l); assert(got.size()==1 && got[0].first=="a");
    aiml_db_vec_search_checked(vs,v,2,8,&l); got=read(l);
    assert(got.size()==4 && got[0].first=="a" && got[1].first=="z" && got[2].first=="m" && got[3].first=="n");
    float shortq[]={1}; aiml_db_vec_search_checked(vs,shortq,1,2,&l); assert(l.size==0);
    float nanq[]={std::numeric_limits<float>::quiet_NaN(),0};
    aiml_db_vec_search_checked(vs,nanq,2,2,&l); assert(l.size==0);
    aiml_db_vec_search_checked(vs,v,2,0,&l); assert(l.size==0);
    aiml_db_vec_search(vs,v,1,&l); got=read(l); assert(got[0].first=="a");
    assert(aiml_db_vec_delete(vs,"a")==1 && aiml_db_vec_len(vs)==3);
    aiml_db_vec_search_checked(vs,v,2,1,&l); got=read(l); assert(got[0].first=="z");
    auto* big=aiml_db_vec_open("random_vec",2);
    std::mt19937 gen(12); std::uniform_real_distribution<float> dist(-1,1);
    std::vector<std::pair<std::string,float>> oracle;
    for(int i=0;i<500;++i) {
        float e[]={dist(gen),dist(gen)}; auto id=std::to_string(i);
        aiml_db_vec_set(big,id.c_str(),e,2);
        oracle.emplace_back(id, e[0]/std::sqrt(e[0]*e[0]+e[1]*e[1]));
    }
    std::sort(oracle.begin(),oracle.end(),[](auto& a,auto& b){return a.second!=b.second?a.second>b.second:a.first<b.first;});
    for(int k: {1,2,5,50,500,700}) {
        aiml_db_vec_search_checked(big,v,2,k,&l); got=read(l);
        assert(got.size()==static_cast<size_t>(std::min(k,500)));
        for(size_t i=0;i<got.size();++i) {assert(got[i].first==oracle[i].first); assert(std::abs(got[i].second-oracle[i].second)<1e-6f);}
    }
    std::thread writer([&]{for(int i=0;i<1000;++i){aiml_db_vec_set(big,"temp",v,2);aiml_db_vec_delete(big,"temp");}});
    std::thread reader([&]{for(int i=0;i<1000;++i){auto n=aiml_db_vec_len(big);assert(n==500||n==501);List r;aiml_db_vec_search_checked(big,v,2,3,&r);assert(r.size==3);read(r);}});
    writer.join(); reader.join();
    check_parallel=true;
    std::thread search_one([&]{ List result; aiml_db_vec_search_checked(big,v,2,1,&result); read(result); });
    std::thread search_two([&]{ List result; aiml_db_vec_search_checked(big,v,2,1,&result); read(result); });
    search_one.join(); search_two.join();
    check_parallel=false;
    assert(concurrent_hits==2 && !serialized.load());
    // Swap-delete must repair the moved vector's ID-to-slot mapping.
    void* moved=aiml_db_vec_open("moved_vec",2);
    aiml_db_vec_set(moved,"first",v,2);
    aiml_db_vec_set(moved,"middle",other,2);
    aiml_db_vec_set(moved,"last",neg,2);
    assert(aiml_db_vec_delete(moved,"middle")==1);
    aiml_db_vec_set(moved,"last",v,2);
    aiml_db_vec_search_checked(moved,v,2,2,&l);
    got=read(l);
    assert(got.size()==2 && got[0].first=="first" && got[1].first=="last");
    assert(aiml_db_vec_delete(moved,"last")==1 && aiml_db_vec_len(moved)==1);
    // Replay the original WAL format in a separate process, including overwrite
    // and deletion of a non-final slot.
    const pid_t child=fork();
    assert(child>=0);
    if(child==0) {
        void* durable=aiml_db_vec_open_persist("durable",2,argv[1]);
        if(!durable) { _exit(1); }
        aiml_db_vec_set(durable,"a",v,2);
        aiml_db_vec_set(durable,"b",other,2);
        aiml_db_vec_set(durable,"c",neg,2);
        aiml_db_vec_delete(durable,"b");
        aiml_db_vec_set(durable,"c",v,2);
        _exit(0);
    }
    int status=0;
    assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    void* durable=aiml_db_vec_open_persist("durable",2,argv[1]);
    assert(durable && aiml_db_vec_open_persist("durable",3,argv[1])==nullptr);
    aiml_db_vec_search_checked(durable,v,2,2,&l);
    got=read(l);
    assert(got.size()==2 && got[0].first=="a" && got[1].first=="c");
    assert(aiml_db_vec_delete(durable,"c")==1 && aiml_db_vec_len(durable)==1);
    std::cout << "PASS: native VecStore top-k, bounds, legacy ABI, exact oracle, concurrent length/search" << std::endl;
}

