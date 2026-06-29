// prefetch.h
// ARM64 instruction-prefetch primitives.
//
// IMPORTANT: __builtin_prefetch() emits a DATA prefetch (PRFM PLD...), NOT an
// instruction prefetch. For instruction prefetch you MUST emit PRFM PLI...
// yourself, which is what these helpers do. After building, verify with:
//     objdump -d ./bench_callchain | grep -i 'prfm.*pli'
// You should see e.g. `prfm plil2keep, [x0]`.
//
// prfop layout on AArch64 is <type><target><policy>:
//   type   : PLI (preload instructions)   [also PLD load / PST store]
//   target : L1 | L2 | L3
//   policy : KEEP (temporal/retained) | STRM (streaming/non-temporal)
//
// Your stated main target is L2, so prefetch_i_l2() (PLIL2KEEP) is the workhorse.
// PLIL2STRM is offered for "touch once, don't pollute" sequences.

#pragma once
#include <cstddef>

#if defined(__aarch64__)

static inline void prefetch_i_l1(const void* p) {
    asm volatile("prfm plil1keep, [%0]\n\t" : : "r"(p) : "memory");
}
static inline void prefetch_i_l2(const void* p) {
    asm volatile("prfm plil2keep, [%0]\n\t" : : "r"(p) : "memory");
}
static inline void prefetch_i_l2_strm(const void* p) {
    asm volatile("prfm plil2strm, [%0]\n\t" : : "r"(p) : "memory");
}
static inline void prefetch_i_l3(const void* p) {
    asm volatile("prfm plil3keep, [%0]\n\t" : : "r"(p) : "memory");
}

#else  // ---- non-AArch64 host: compile/logic only, NOT a valid measurement ----
// These let you prototype the harness logic on an x86/other dev box. They emit a
// DATA prefetch, which does not exercise the instruction-fetch path. Do not draw
// any conclusions from numbers gathered on a non-ARM host.
static inline void prefetch_i_l1(const void* p) { __builtin_prefetch(p, 0, 3); }
static inline void prefetch_i_l2(const void* p) { __builtin_prefetch(p, 0, 2); }
static inline void prefetch_i_l2_strm(const void* p) { __builtin_prefetch(p, 0, 0); }
static inline void prefetch_i_l3(const void* p) { __builtin_prefetch(p, 0, 1); }

#endif

// Typical AArch64 cache line. Override with -DCACHE_LINE=... if your core differs.
#ifndef CACHE_LINE
#define CACHE_LINE 64
#endif
