// bench_callchain.cpp
// PRIMARY EXPERIMENT: a data-driven chain of calls into a large table of leaf
// functions. This isolates the quadrant where software instruction prefetch can
// beat hardware:
//
//   order=identity  -> executes leaves in address order  = SEQUENTIAL control
//                      flow over a contiguous layout. HW next-line prefetch and
//                      the branch predictor already nail this. NEGATIVE CONTROL:
//                      prefetch should NOT help (and may slightly hurt).
//
//   order=random    -> executes a random PERMUTATION of the leaves = the visit
//                      sequence is known from data (the permutation array) but
//                      the targets are scattered and, once the footprint exceeds
//                      the BTB / L1I, hardware cannot keep up. This is where
//                      PRFM PLIL2KEEP should win, and the win should APPEAR as
//                      you sweep the footprint past the L2 size.
//
// Build:
//   clang++ -O2 -std=c++17 -march=armv8-a bench_callchain.cpp -o bench_callchain
// Sweep footprint to find where prefetch starts paying off:
//   ./bench_callchain --cpu 7 --order random --sweep
//
// Usage:
//   --cpu N        pin to CPU N (pick a big core; default: no pin)
//   --leaves M     number of participating leaves (<= KMAX)        [default KMAX]
//   --order MODE   identity | random                               [default random]
//   --K N          prefetch lookahead in iterations                [default 2]
//   --lines N      cache lines prefetched per target               [default 2]
//   --trials N     measured trials (median reported)               [default 15]
//   --inner N      inner repeats per trial (amortizes start/stop)  [default 8]
//   --evict        force-cold I-cache each trial (study first-touch)
//   --sweep        ignore --leaves; sweep a built-in footprint ladder

#include "report.h"
#include <cstdlib>
#include <cstring>

struct Args {
    int cpu = -1, leaves = KMAX, K = 2, lines = 2, trials = 15, inner = 8;
    bool evict = false, sweep = false;
    std::string order = "random";
    uint64_t seed = 0xC0FFEE;
};

static Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&]() { return (i + 1 < argc) ? argv[++i] : (char*)"0"; };
        if (s == "--cpu") a.cpu = atoi(next());
        else if (s == "--leaves") a.leaves = atoi(next());
        else if (s == "--order") a.order = next();
        else if (s == "--K") a.K = atoi(next());
        else if (s == "--lines") a.lines = atoi(next());
        else if (s == "--trials") a.trials = atoi(next());
        else if (s == "--inner") a.inner = atoi(next());
        else if (s == "--seed") a.seed = strtoull(next(), nullptr, 0);
        else if (s == "--evict") a.evict = true;
        else if (s == "--sweep") a.sweep = true;
        else { fprintf(stderr, "unknown arg: %s\n", s.c_str()); }
    }
    if (a.leaves > KMAX) a.leaves = KMAX;
    return a;
}

static std::vector<int> build_idx(const Args& a, int m) {
    if (a.order == "identity") return order_identity(m);
    return order_random_perm(m, a.seed);
}

static void run_one(const Args& a, int m) {
    const auto& tbl = leaf_table();
    Footprint fp = measure_footprint(tbl.data(), m);
    std::vector<int> idx = build_idx(a, m);

    Metrics base = measure_variant<false>(tbl.data(), idx.data(), idx.size(),
                                          a.K, a.lines, a.trials, a.inner, a.evict);
    Metrics pf   = measure_variant<true>(tbl.data(), idx.data(), idx.size(),
                                         a.K, a.lines, a.trials, a.inner, a.evict);

    char title[128];
    snprintf(title, sizeof(title), "callchain order=%s leaves=%d%s",
             a.order.c_str(), m, a.evict ? " evict" : "");
    print_compare(title, fp, a.K, a.lines, a.trials, a.inner, base, pf);
}

int main(int argc, char** argv) {
    Args a = parse(argc, argv);

#if defined(__aarch64__)
    printf("[arch] aarch64 -- real PRFM PLI instruction prefetch active\n");
#else
    printf("[arch] NON-aarch64 -- fallback DATA prefetch; numbers are NOT valid,\n"
           "       use this build only to check the harness logic.\n");
#endif
    if (a.cpu >= 0)
        printf("[affinity] pin CPU %d: %s\n", a.cpu, pin_cpu(a.cpu) ? "ok" : "FAILED");
    printf("[config] LEAF_REPS=%d KMAX=%d CACHE_LINE=%d\n", LEAF_REPS, KMAX, CACHE_LINE);

    if (a.sweep) {
        int ladder[] = {16, 32, 64, 128, 256, 384, 512, 768, 1024, 1536, 2048};
        for (int m : ladder) {
            if (m > KMAX) break;
            run_one(a, m);
        }
        printf("\n[sweep done] Look for the footprint where cycles/op and "
               "stall_frontend/op begin to drop -- that is your L1I/L2 spill point.\n");
    } else {
        run_one(a, a.leaves);
    }
    return 0;
}
