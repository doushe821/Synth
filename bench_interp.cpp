// bench_interp.cpp
// SECOND PATTERN: bytecode-interpreter / indirect-dispatch style. A "program" is
// a stream of opcodes; each opcode selects a handler (a leaf function) through a
// dispatch table. This mirrors language VMs, regex engines, protocol decoders --
// the classic place the hardware indirect predictor struggles when there are
// many distinct handlers and/or a cold tail.
//
// Because the program is in memory, the handler for program[pc+K] is known
// ahead of time, so we can PRFM PLIL2KEEP it while the current handler runs --
// exactly the "prefetch the next bytecode's handler" trick.
//
//   --skew uniform : every handler equally likely -> maximal footprint pressure.
//   --skew zipf    : a few hot handlers (HW handles those), long cold tail
//                    (where prefetch should pay). Tune with --zipf-s.
//
// Build:
//   clang++ -O2 -std=c++17 -march=armv8-a bench_interp.cpp -o bench_interp
// Run:
//   ./bench_interp --cpu 7 --leaves 1024 --proglen 200000 --skew zipf --zipf-s 1.1
//
// Usage:
//   --cpu N        pin to CPU N (big core)                         [default none]
//   --leaves M     number of distinct handlers (<= KMAX)           [default KMAX]
//   --proglen L    program length (opcodes executed per pass)      [default 100000]
//   --skew MODE    uniform | zipf                                  [default zipf]
//   --zipf-s F     zipf skew exponent (higher = more skewed)       [default 1.1]
//   --K N          prefetch lookahead                              [default 3]
//   --lines N      cache lines prefetched per handler              [default 2]
//   --trials N     measured trials                                 [default 15]
//   --inner N      inner repeats per trial                         [default 4]
//   --evict        force-cold I-cache each trial

#include "report.h"
#include <cstdlib>
#include <cstring>

struct Args {
    int cpu = -1, leaves = KMAX, proglen = 100000, K = 3, lines = 2,
        trials = 15, inner = 4;
    double zipf_s = 1.1;
    bool evict = false;
    std::string skew = "zipf";
    uint64_t seed = 0xBEEF1234;
};

static Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&]() { return (i + 1 < argc) ? argv[++i] : (char*)"0"; };
        if (s == "--cpu") a.cpu = atoi(next());
        else if (s == "--leaves") a.leaves = atoi(next());
        else if (s == "--proglen") a.proglen = atoi(next());
        else if (s == "--skew") a.skew = next();
        else if (s == "--zipf-s") a.zipf_s = atof(next());
        else if (s == "--K") a.K = atoi(next());
        else if (s == "--lines") a.lines = atoi(next());
        else if (s == "--trials") a.trials = atoi(next());
        else if (s == "--inner") a.inner = atoi(next());
        else if (s == "--seed") a.seed = strtoull(next(), nullptr, 0);
        else if (s == "--evict") a.evict = true;
        else fprintf(stderr, "unknown arg: %s\n", s.c_str());
    }
    if (a.leaves > KMAX) a.leaves = KMAX;
    return a;
}

int main(int argc, char** argv) {
    Args a = parse(argc, argv);

#if defined(__aarch64__)
    printf("[arch] aarch64 -- real PRFM PLI instruction prefetch active\n");
#else
    printf("[arch] NON-aarch64 -- fallback DATA prefetch; numbers are NOT valid.\n");
#endif
    if (a.cpu >= 0)
        printf("[affinity] pin CPU %d: %s\n", a.cpu, pin_cpu(a.cpu) ? "ok" : "FAILED");
    printf("[config] LEAF_REPS=%d KMAX=%d CACHE_LINE=%d\n", LEAF_REPS, KMAX, CACHE_LINE);

    const auto& tbl = leaf_table();
    Footprint fp = measure_footprint(tbl.data(), a.leaves);

    std::vector<int> prog = (a.skew == "uniform")
        ? program_uniform(a.leaves, a.proglen, a.seed)
        : program_zipf(a.leaves, a.proglen, a.zipf_s, a.seed);

    Metrics base = measure_variant<false>(tbl.data(), prog.data(), prog.size(),
                                          a.K, a.lines, a.trials, a.inner, a.evict);
    Metrics pf   = measure_variant<true>(tbl.data(), prog.data(), prog.size(),
                                         a.K, a.lines, a.trials, a.inner, a.evict);

    std::string skew_label = a.skew;
    if (a.skew == "zipf") skew_label += "(s=" + std::to_string(a.zipf_s) + ")";
    char title[200];
    snprintf(title, sizeof(title), "interp skew=%s leaves=%d proglen=%d%s",
             skew_label.c_str(), a.leaves, a.proglen, a.evict ? " evict" : "");
    print_compare(title, fp, a.K, a.lines, a.trials, a.inner, base, pf);
    return 0;
}
