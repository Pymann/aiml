#!/usr/bin/env python3
"""Compile time of a generated group of N instances with three edges each, against
the same program wired by hand.  usage: compile_time.py [reps] [compiler...]"""
import pathlib, resource, statistics, subprocess, sys, tempfile, time
here = pathlib.Path(__file__).resolve().parent
reps = int(sys.argv[1]) if len(sys.argv) > 1 else 5
compilers = sys.argv[2:] or ["g++", "clang++"]
STEPS = (1, 3, 7)

def group(n):
    o = ['#include "classgroup.hpp"', "using namespace cg::literals;"]
    for i in range(n):
        o.append(f"struct B{i} {{ int v = {i}; int get() const {{ return v; }} }};")
        see = " + ".join(f's.see("i{(i+k)%n}"_i).get()' for k in STEPS)
        o.append(f"template <class S> struct M{i} {{ int run() {{ auto& s = cg::self(this); return s.get() + {see}; }} }};")
    insts = ",\n".join(f'cg::instance<"i{i}", B{i}, cg::sees<{", ".join(chr(34)+f"i{(i+k)%n}"+chr(34) for k in STEPS)}>, cg::methods<M{i}>>' for i in range(n))
    o.append(f"struct Spec {{ using instances = cg::instances<{insts}>; }};")
    o.append("int main() { cg::group<Spec> g; int r = 0;")
    o += [f'r += g["i{i}"_i].run();' for i in range(n)]
    return "\n".join(o + ["return r & 1; }"])

def hand(n):
    o = [f"struct N{i};" for i in range(n)]
    for i in range(n):
        o.append(f"struct B{i} {{ int v = {i}; int get() const {{ return v; }} }};")
        o.append(f"struct N{i} : B{i} {{ " + " ".join(f"N{(i+k)%n}* p{k};" for k in STEPS) + " int run(); };")
    for i in range(n):
        o.append(f"inline int N{i}::run() {{ return get() + " + " + ".join(f"p{k}->get()" for k in STEPS) + "; }")
    o.append("struct G { " + " ".join(f"N{i} i{i};" for i in range(n)) + " G() {")
    o += [f"i{i}.p{k} = &i{(i+k)%n};" for i in range(n) for k in STEPS]
    o.append("} };\nint main() { G g; int r = 0;")
    o += [f"r += g.i{i}.run();" for i in range(n)]
    return "\n".join(o + ["return r & 1; }"])

with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    files = [("header", 0, '#include "classgroup.hpp"\nint main() {}\n')]
    for n in (10, 20, 40, 80, 160):
        files += [("group", n, group(n)), ("hand", n, hand(n))]
    print("compiler\tform\tN\tmedian_s\tmin_s\tmax_s")
    for cxx in compilers:
        t = {}
        for _ in range(reps):
            for form, n, src in files:
                f = d / f"{form}{n}.cpp"; f.write_text(src)
                a = time.perf_counter()
                subprocess.run([cxx, "-std=c++20", "-O2", f"-I{here.parent/'include'}", "-c", str(f), "-o", str(d / "o")], check=True)
                t.setdefault((form, n), []).append(time.perf_counter() - a)
        for (form, n), v in t.items():
            print(f"{cxx}\t{form}\t{n}\t{statistics.median(v):.3f}\t{min(v):.3f}\t{max(v):.3f}", flush=True)
