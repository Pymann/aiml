// One subsystem, wired in three ways: class group, hand-written pointers, and
// injected interfaces.  The services and the work are the same in all three.
//   engine -> cache -> store,  engine -> queue -> engine (a cycle)
#include "classgroup.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace cg::literals;
using u64 = std::uint64_t;

struct Store  { u64 reads = 0;  u64 load(u64 k) { ++reads; return k * 0x9E3779B97F4A7C15ull; } };
struct Cache  { u64 key[64]{}, val[64]{}; };
struct Queue  { u64 item[8]{}; unsigned n = 0; };
struct Engine { u64 acc = 1; void absorb(u64 v) { acc = (acc ^ v) * 0x100000001B3ull; } };

// The coordination code, written once.  `store`, `cache`, ... are the ways to a sibling.
template <class C, class S> inline u64 lookup(C& c, S&& store, u64 k) {
    const auto i = k & 63;
    if (c.key[i] != k) { c.key[i] = k; c.val[i] = store().load(k); }
    return c.val[i];
}
template <class Q, class E> inline void push(Q& q, E&& engine, u64 v) {
    q.item[q.n++] = v;
    if (q.n == 8) { while (q.n) engine().absorb(q.item[--q.n]); }
}

// --- 1. class group
template <class Self> struct CacheM  { u64 lookup(u64 k) { auto& s = cg::self(this); return ::lookup(s, [&]() -> auto& { return s.see("store"_i); }, k); } };
template <class Self> struct QueueM  { void push(u64 v)  { auto& s = cg::self(this); ::push(s, [&]() -> auto& { return s.see("engine"_i); }, v); } };
template <class Self> struct EngineM { void step(u64 k)  { auto& s = cg::self(this); s.see("queue"_i).push(s.see("cache"_i).lookup(k)); } };
struct Spec {
    using instances = cg::instances<
        cg::instance<"store", Store>,
        cg::instance<"cache", Cache, cg::sees<"store">, cg::methods<CacheM>>,
        cg::instance<"queue", Queue, cg::sees<"engine">, cg::methods<QueueM>>,
        cg::instance<"engine", Engine, cg::sees<"cache", "queue">, cg::methods<EngineM>>>;
};
using Group = cg::group<Spec>;

// --- 2. by hand: one pointer per edge
struct HEngine;
struct HCache : Cache { Store* store = nullptr; u64 lookup(u64 k) { return ::lookup(*this, [&]() -> auto& { return *store; }, k); } };
struct HQueue : Queue { HEngine* engine = nullptr; void push(u64 v); };
struct HEngine : Engine { HCache* cache = nullptr; HQueue* queue = nullptr; void step(u64 k) { queue->push(cache->lookup(k)); } };
inline void HQueue::push(u64 v) { ::push(*this, [&]() -> auto& { return *engine; }, v); }
struct Hand {
    Store store; HCache cache; HQueue queue; HEngine engine;
    Hand() { cache.store = &store; queue.engine = &engine; engine.cache = &cache; engine.queue = &queue; }
    Hand(const Hand&) = delete;
};

// --- 3. injected interfaces, services on the heap
struct IStore  { virtual u64 load(u64) = 0; virtual ~IStore() = default; };
struct ICache  { virtual u64 lookup(u64) = 0; virtual ~ICache() = default; };
struct IQueue  { virtual void push(u64) = 0; virtual ~IQueue() = default; };
struct IEngine { virtual void absorb(u64) = 0; virtual void step(u64) = 0; virtual ~IEngine() = default; };
struct VStore  : IStore { Store s; u64 load(u64 k) override { return s.load(k); } };
struct VCache  : ICache { Cache c; IStore* store; explicit VCache(IStore* s) : store(s) {} u64 lookup(u64 k) override { return ::lookup(c, [&]() -> auto& { return *store; }, k); } };
struct VQueue  : IQueue { Queue q; IEngine* engine = nullptr; void push(u64 v) override { ::push(q, [&]() -> auto& { return *engine; }, v); } };
struct VEngine : IEngine { Engine e; ICache* cache; IQueue* queue; VEngine(ICache* c, IQueue* q) : cache(c), queue(q) {}
    void absorb(u64 v) override { e.absorb(v); } void step(u64 k) override { queue->push(cache->lookup(k)); } };
struct Virtual {
    std::unique_ptr<VStore> store = std::make_unique<VStore>();
    std::unique_ptr<VCache> cache = std::make_unique<VCache>(store.get());
    std::unique_ptr<VQueue> queue = std::make_unique<VQueue>();
    std::unique_ptr<VEngine> engine = std::make_unique<VEngine>(cache.get(), queue.get());
    Virtual() { queue->engine = engine.get(); }
};

// The optimizer must not see how the objects were built.
template <class T> [[gnu::noinline]] T* hide(T* p) { asm volatile("" : "+r"(p) : : "memory"); return p; }

[[gnu::noinline]] void run_group(Group& g, u64 n)     { for (u64 i = 0; i < n; ++i) g["engine"_i].step(i * 7 & 127); }
[[gnu::noinline]] void run_hand(Hand& h, u64 n)       { for (u64 i = 0; i < n; ++i) h.engine.step(i * 7 & 127); }
[[gnu::noinline]] void run_virtual(IEngine& e, u64 n) { for (u64 i = 0; i < n; ++i) e.step(i * 7 & 127); }

template <class F> double ns(F f, u64 n) {
    const auto a = std::chrono::steady_clock::now(); f();
    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - a).count() / double(n);
}

int main(int argc, char** argv) {
    auto g = std::make_unique<Group>(); auto h = std::make_unique<Hand>(); auto v = std::make_unique<Virtual>();
    Group* gp = hide(g.get()); Hand* hp = hide(h.get()); IEngine* vp = hide<IEngine>(v->engine.get());
    if (argc > 2) {   // one variant only, for instruction counts
        const u64 n = std::strtoull(argv[2], nullptr, 10);
        if (!std::strcmp(argv[1], "group")) run_group(*gp, n);
        if (!std::strcmp(argv[1], "hand")) run_hand(*hp, n);
        if (!std::strcmp(argv[1], "virtual")) run_virtual(*vp, n);
        return 0;
    }
    constexpr u64 n = 20'000'000; constexpr int reps = 31;
    std::vector<double> t[3];
    for (int r = 0; r < reps; ++r) {   // interleaved, so drift hits all three
        t[0].push_back(ns([&] { run_group(*gp, n); }, n));
        t[1].push_back(ns([&] { run_hand(*hp, n); }, n));
        t[2].push_back(ns([&] { run_virtual(*vp, n); }, n));
    }
    if ((*gp)["engine"_i].acc != hp->engine.acc || hp->engine.acc != v->engine->e.acc) { std::puts("results differ"); return 1; }
    const char* name[] = {"group", "hand", "virtual"};
    for (int k = 0; k < 3; ++k) {
        std::sort(t[k].begin(), t[k].end());
        std::printf("%-8s median %.3f ns  p10 %.3f  p90 %.3f\n", name[k], t[k][reps / 2], t[k][reps / 10], t[k][reps - 1 - reps / 10]);
    }
    std::printf("bytes: group %zu, hand %zu, services alone %zu\n", sizeof(Group), sizeof(Hand),
                sizeof(Store) + sizeof(Cache) + sizeof(Queue) + sizeof(Engine));
}
