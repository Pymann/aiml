// spec/23 §4.1 — host parallelism.  Three questions, three functions:
//   core_count            physical cores            → CPU-bound pools
//   logical_thread_count  affinity mask             → what can run at the same time
//   quota_thread_count    cgroup cpu.max            → what the container allows
// All values are read ONCE per process and cached (spec: deterministic
// within a process, category 2 = callable from any thread).  A
// quota does NOT shrink the affinity mask — that is why it is a value of its own.
#include <array>
#include "cpu_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <thread>
#include <set>
#include <string>
#include <cstdio>
#ifdef __linux__
#include <sched.h>
#include <unistd.h>
#endif

namespace {

// Lower bound 1: never return 0, otherwise a sizing formula divides by 0.
int32_t at_least_one(intptr_t v) { return v >= 1 ? static_cast<int32_t>(v) : 1; }

int32_t read_logical() {
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        const int32_t n = CPU_COUNT(&set);
        if (n >= 1) { return n; }
    }
#endif
    return at_least_one(static_cast<long>(std::thread::hardware_concurrency()));
}

// Physical cores: count the (package_id, core_id) pairs of the allowed CPUs.  Only
// CPUs from the affinity mask, so that core_count <= logical_thread_count holds
// (otherwise a taskset process would report more cores than usable threads).
int32_t read_physical(int32_t logical) {
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    const bool have_mask = (sched_getaffinity(0, sizeof(set), &set) == 0);
    std::set<std::pair<long, long>> cores;
    for (int32_t cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (have_mask && !CPU_ISSET(cpu, &set)) { continue; }
        std::array<char, 160> path{};
        intptr_t pkg = 0;
        intptr_t core = -1;
        aiml::rt::text_write(path.data(), sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
        FILE* f = aiml::rt::file_open(path.data(), "r");
        if (f == nullptr) { continue; }                      // CPU does not exist (or no sysfs)
        if (aiml::rt::file_scan(f, "%ld", &core) != 1) { core = -1; }
        static_cast<void>(aiml::rt::file_close(f));
        if (core < 0) { continue; }
        aiml::rt::text_write(path.data(), sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
        f = aiml::rt::file_open(path.data(), "r");
        if (f != nullptr) {
            if (aiml::rt::file_scan(f, "%ld", &pkg) != 1) { pkg = 0; }
            static_cast<void>(aiml::rt::file_close(f));
        }
        cores.insert({pkg, core});
    }
    if (!cores.empty()) {
        const int32_t n = static_cast<int32_t>(cores.size());
        return n <= logical ? n : logical;     // topology must never exceed the mask
    }
#endif
    return logical;                            // Topologie unlesbar → konservativ
}

// cgroup v2: "/sys/fs/cgroup/cpu.max" = "<quota|max> <period>".
// cgroup v1: cpu.cfs_quota_us (-1 = unlimited) / cpu.cfs_period_us.
// Return: whole threads, rounded down, min 1; without a quota → logical.
int32_t read_quota(int32_t logical) {
#ifdef __linux__
    if (FILE* const f = aiml::rt::file_open("/sys/fs/cgroup/cpu.max", "r"); f != nullptr) {
        std::array<char, 64> quota = {0};
        intptr_t period = 0;
        const int32_t got = aiml::rt::file_scan(f, "%63s %ld", quota.data(), &period);
        static_cast<void>(aiml::rt::file_close(f));
        if (got == 2 && period > 0 && aiml::rt::str_compare(quota.data(), "max") != 0) {
            const intptr_t q = aiml::rt::text_to_long(quota.data(), nullptr, 10);
            if (q > 0) {
                const intptr_t threads = q / period;     // round down, but never below 1
                const int32_t n = at_least_one(threads);
                return n <= logical ? n : logical;
            }
        }
    }
    intptr_t v1_quota = -1;
    intptr_t v1_period = 0;
    if (FILE* const f = aiml::rt::file_open("/sys/fs/cgroup/cpu/cpu.cfs_quota_us", "r"); f != nullptr) {
        if (aiml::rt::file_scan(f, "%ld", &v1_quota) != 1) { v1_quota = -1; }
        static_cast<void>(aiml::rt::file_close(f));
    }
    if (FILE* const f = aiml::rt::file_open("/sys/fs/cgroup/cpu/cpu.cfs_period_us", "r"); f != nullptr) {
        if (aiml::rt::file_scan(f, "%ld", &v1_period) != 1) { v1_period = 0; }
        static_cast<void>(aiml::rt::file_close(f));
    }
    if (v1_quota > 0 && v1_period > 0) {
        const int32_t n = at_least_one(v1_quota / v1_period);
        return n <= logical ? n : logical;
    }
#endif
    return logical;                            // no quota set
}

struct CpuInfo {
    int32_t logical;
    int32_t physical;
    int32_t quota;
    CpuInfo() {
        logical  = at_least_one(read_logical());
        physical = at_least_one(read_physical(logical));
        quota    = at_least_one(read_quota(logical));
    }
};

// Function-local static: initialised thread-safely (C++11 magic static), so
// callable from any thread without a mutex of its own (spec/47 category 2).
const CpuInfo& info() {
    static const CpuInfo cached;
    return cached;
}

} // namespace

extern "C" int32_t aiml_sys_core_count(void)           { return info().physical; }
extern "C" int32_t aiml_sys_logical_thread_count(void) { return info().logical; }
extern "C" int32_t aiml_sys_quota_thread_count(void)   { return info().quota; }
