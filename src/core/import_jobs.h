// spec/68 F68-196 — work of one compile, spread over processes.
//
// The imports of a program are compiled independently of each other: each writes its own
// object and reports its facts.  With `-j <n>` every import gets a process of its own, `n`
// at a time.  Processes and not threads, because one process compiles one module at a
// time (spec/62 F62-99); forked and not started anew, because the child then has the
// parsed defines, assets and import graph already.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace aiml {

// A number of jobs from the command line or the environment; -1 when `text` is none.
int32_t jobsFromText(const std::string& text);

struct ForkResult {
    std::string out;       // what the child wrote to stdout
    std::string err;       // … and to stderr
    std::string data;      // what `work` returned
    std::string failure;   // "" when the child ended properly, else how it did not
};

// Runs work(i) for every i in `order` in a forked child, at most `jobs` at once and
// started in that order; the result of i is at index i.  The calling process must have
// no other thread: only the calling one exists in the child.
std::vector<ForkResult> forkEach(const std::vector<size_t>& order, int32_t jobs,
                                 const std::function<std::string(size_t)>& work);

}  // namespace aiml
