// microbench.h
// Shared machinery for the instruction-prefetch microbenchmarks.
//
// The "code under test" is a table of many small, NON-INLINED, byte-distinct
// leaf functions, each aligned to a cache line. Executing them in a data-driven
// order (a permutation, or a bytecode-like program) is what creates the
// scattered, BTB-overflowing front-end pressure that hardware struggles with.
//
// Anti-foot-gun measures baked in:
//   * leaves are noinline + aligned, so the call structure and I-cache footprint
//     survive optimization;
//   * each leaf body carries a per-template immediate, so Identical Code Folding
//     cannot merge them (and ICF is off by default in lld/ld anyway);
//   * results are accumulated and checksummed, so dead-code elimination cannot
//     delete the work;
//   * leaves are reached only through a function-pointer table, so the compiler
//     cannot devirtualize/inline the indirect calls.
//
// Compile-time knobs (override with -D...):
//   LEAF_REPS  : ALU ops per leaf  -> sets per-leaf code size (4 bytes each).
//   KMAX       : number of leaves stamped into the binary.
// Footprint of a run = (#participating leaves) * (leaf size). The harness also
// MEASURES the real footprint from the linked addresses and prints it.

#pragma once
#include "prefetch.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <random>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <pthread.h>
#include <unistd.h>
#endif

#ifndef LEAF_REPS
#define LEAF_REPS 256   // ~256*4 = 1024 bytes of body per leaf
#endif
#ifndef KMAX
#define KMAX 1024       // ~1024 * ~1.1KB ~= 1.1 MB of hot code stamped
#endif

#define MB_STR2(s) #s
#define MB_STR(s) MB_STR2(s)

using LeafFn = int (*)(int);

// One leaf function. The dependent ADD chain gives each leaf a predictable
// duration (~LEAF_REPS cycles) so a one-leaf prefetch lookahead has real lead
// time to hide an L2/L3 miss.
template <int N>
__attribute__((noinline, aligned(CACHE_LINE)))
int leaf(int x) {
#if defined(__aarch64__)
    asm volatile(
        ".rept " MB_STR(LEAF_REPS) "\n\t"
        "add %w[a], %w[a], #%c[imm]\n\t"
        ".endr\n\t"
        : [a] "+r"(x)
        : [imm] "i"(1 + (N % 4000))   // <=4000 keeps within ADD imm12 range
        :);
    return x;
#else
    // Portable fallback (logic only). Volatile barrier defeats optimization.
    volatile int a = x;
    for (int k = 0; k < LEAF_REPS; ++k) {
        a += 1 + (N % 4000);
        asm volatile("" : "+r"(a) : :);
    }
    return a;
#endif
}

template <int... Is>
constexpr std::array<LeafFn, sizeof...(Is)> make_table(std::integer_sequence<int, Is...>) {
    return {{ &leaf<Is>... }};
}

inline const std::array<LeafFn, KMAX>& leaf_table() {
    static const auto t = make_table(std::make_integer_sequence<int, KMAX>{});
    return t;
}

// -------------------------- the measured kernel -----------------------------
// DoPrefetch is a template parameter so the baseline build has ZERO prefetch
// overhead (the branch is compiled out entirely). `lines` cache lines of each
// upcoming target are prefetched into L2, `K` iterations ahead.
//
// NOTE: looking up table[idx[i+K]] is a data load that the real BOLT-inserted
// prefetch (a PC-relative literal to the target) would not need. So any speedup
// you measure here is CONSERVATIVE / a lower bound on the achievable benefit.
template <bool DoPrefetch>
__attribute__((noinline))
int run_sequence(const LeafFn* table, const int* idx, size_t n,
                 int seed, int K, int lines) {
    int acc = seed;
    for (size_t i = 0; i < n; ++i) {
        if (DoPrefetch) {
            size_t j = i + (size_t)K;
            if (j < n) {
                const unsigned char* t =
                    reinterpret_cast<const unsigned char*>(table[idx[j]]);
                for (int l = 0; l < lines; ++l)
                    prefetch_i_l2(t + (size_t)CACHE_LINE * l);
            }
        }
        acc = table[idx[i]](acc);
    }
    return acc;
}

// ------------------------------- utilities ----------------------------------

inline bool pin_cpu(int cpu) {
#if defined(__linux__)
    if (cpu < 0) return true;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    (void)cpu; return false;
#endif
}

inline double now_ns() {
    timespec ts;
#if defined(CLOCK_MONOTONIC_RAW)
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

inline double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t m = v.size() / 2;
    return (v.size() & 1) ? v[m] : 0.5 * (v[m - 1] + v[m]);
}

inline double iqr(std::vector<double> v) {
    if (v.size() < 4) return 0.0;
    std::sort(v.begin(), v.end());
    auto q = [&](double f) {
        double idx = f * (v.size() - 1);
        size_t lo = (size_t)idx;
        double frac = idx - lo;
        return lo + 1 < v.size() ? v[lo] * (1 - frac) + v[lo + 1] * frac : v[lo];
    };
    return q(0.75) - q(0.25);
}

// Measured footprint (KB) and per-leaf stride of the first `count` leaves, taken
// from their actual linked addresses.
struct Footprint { double kb; double leaf_stride; uintptr_t lo; uintptr_t hi; };

inline Footprint measure_footprint(const LeafFn* table, size_t count) {
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t a = reinterpret_cast<uintptr_t>(table[i]);
        lo = std::min(lo, a);
        hi = std::max(hi, a);
    }
    double leaf = (LEAF_REPS * 4 + (CACHE_LINE - 1)) & ~(uintptr_t)(CACHE_LINE - 1);
    double span_kb = count ? (double)(hi - lo + (uintptr_t)leaf) / 1024.0 : 0.0;
    return {span_kb, leaf, lo, hi};
}

// Force-cold the instruction working set across the whole stamped table. Uses
// the JIT/self-modifying-code cache-maintenance builtin, which on AArch64 issues
// IC invalidate (and DC clean) over the range. Overhead lives OUTSIDE the
// measured region. Use --evict to study cold first-touch instead of steady state.
inline void evict_icache_all() {
    const auto& t = leaf_table();
    Footprint fp = measure_footprint(t.data(), t.size());
#if defined(__GNUC__)
    __builtin___clear_cache(reinterpret_cast<char*>(fp.lo),
                            reinterpret_cast<char*>(fp.hi + (uintptr_t)fp.leaf_stride));
#endif
}

// ------------------------- index-array generators ---------------------------

inline std::vector<int> order_identity(int m) {
    std::vector<int> v(m);
    for (int i = 0; i < m; ++i) v[i] = i;
    return v;
}

inline std::vector<int> order_random_perm(int m, uint64_t seed) {
    std::vector<int> v = order_identity(m);
    std::mt19937_64 rng(seed);
    std::shuffle(v.begin(), v.end(), rng);
    return v;
}

// Uniform random "program" of length len over [0, m).
inline std::vector<int> program_uniform(int m, int len, uint64_t seed) {
    std::vector<int> v(len);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> d(0, m - 1);
    for (int i = 0; i < len; ++i) v[i] = d(rng);
    return v;
}

// Zipf-skewed program: a few hot handlers (HW predicts/caches those well), long
// cold tail (where prefetch should pay off). s>0 controls skew.
inline std::vector<int> program_zipf(int m, int len, double s, uint64_t seed) {
    std::vector<double> w(m);
    for (int i = 0; i < m; ++i) w[i] = 1.0 / std::pow((double)(i + 1), s);
    std::mt19937_64 rng(seed);
    std::discrete_distribution<int> d(w.begin(), w.end());
    std::vector<int> v(len);
    for (int i = 0; i < len; ++i) v[i] = d(rng);
    return v;
}
