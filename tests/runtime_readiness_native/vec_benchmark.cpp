#include "src/sys/db_runtime.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <vector>

extern "C" char* aiml_str_dup(const char* s) { return ::strdup(s); }
struct List { int32_t size=0,capacity=0; void** data=nullptr; };
struct Result { const char* id; float score; };
using Clock = std::chrono::steady_clock;
static double millis(Clock::duration d) {
    return std::chrono::duration<double,std::milli>(d).count();
}

int main(int argc, char** argv) {
    if (argc != 5) { std::cerr << "usage: vec_benchmark rows dims clients queries_per_client\n"; return 2; }
    const int rows=std::stoi(argv[1]), dims=std::stoi(argv[2]);
    const int clients=std::stoi(argv[3]), queries=std::stoi(argv[4]);
    if (rows<100 || dims<16 || clients<1 || clients>32 || queries<1 || queries>1000
        || static_cast<uint64_t>(rows)*static_cast<uint64_t>(dims)>300000000ULL
        || clients*queries>rows) { return 2; }
    auto* store=aiml_db_vec_open("benchmark",dims);
    if (!store) { return 2; }
    std::mt19937 prng(170);
    std::uniform_real_distribution<float> distribution(-1.f,1.f);
    std::vector<float> embedding(static_cast<size_t>(dims));
    std::vector<std::vector<float>> samples;
    const auto ingest_start=Clock::now();
    for (int i=0;i<rows;++i) {
        for(auto& coord: embedding) { coord=distribution(prng); }
        auto id=std::to_string(i);
        aiml_db_vec_set(store,id.c_str(),embedding.data(),dims);
        if(i<clients*queries) { samples.push_back(embedding); }
    }
    const double ingestion=millis(Clock::now()-ingest_start);
    assert(aiml_db_vec_len(store)==rows);
    std::atomic<int> ready{0},hits{0};
    std::vector<std::vector<double>> latency(static_cast<size_t>(clients));
    std::vector<std::thread> workers;
    for(int client=0;client<clients;++client) {
        workers.emplace_back([&,client]{
            ++ready;
            while(ready.load()<=clients) { std::this_thread::yield(); }
            auto& local=latency[static_cast<size_t>(client)];
            local.reserve(static_cast<size_t>(queries));
            for(int i=0;i<queries;++i) {
                const int index=client*queries+i;
                List list;
                const auto start=Clock::now();
                aiml_db_vec_search_checked(store,samples[static_cast<size_t>(index)].data(),dims,10,&list);
                local.push_back(millis(Clock::now()-start));
                assert(list.size==10);
                const auto* top=static_cast<Result*>(list.data[0]);
                if(std::to_string(index)==top->id) { ++hits; }
                for(int j=0;j<list.size;++j) {
                    auto* result=static_cast<Result*>(list.data[j]);
                    std::free(const_cast<char*>(result->id));
                    std::free(result);
                }
                std::free(list.data);
            }
        });
    }
    while(ready.load()!=clients) { std::this_thread::yield(); }
    const auto start=Clock::now();
    ++ready;
    for(auto& worker: workers) { worker.join(); }
    const double duration=millis(Clock::now()-start);
    std::vector<double> all;
    for(auto& local: latency) { all.insert(all.end(),local.begin(),local.end()); }
    std::sort(all.begin(),all.end());
    const auto percentile=[&](double p) {
        return all[static_cast<size_t>(std::ceil(p*all.size()))-1];
    };
    struct rusage usage{};
    if(getrusage(RUSAGE_SELF,&usage)!=0) { return 2; }
    std::cout << rows << ',' << dims << ',' << clients << ',' << queries
              << ',' << ingestion << ',' << percentile(.50) << ',' << percentile(.95)
              << ',' << percentile(.99) << ',' << all.size()*1000.0/duration
              << ',' << usage.ru_maxrss << ',' << static_cast<double>(hits)/all.size() << '\n';
    return hits==static_cast<int>(all.size()) ? 0 : 1;
}
