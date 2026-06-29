// report.h
// Runs the baseline and prefetch variants over the same index array, gathers
// PMU + wall-clock medians across trials, verifies both variants compute the
// same checksum (prefetch must not change semantics), and prints a comparison.

#pragma once
#include "microbench.h"
#include "perf_counters.h"

#include <cstdio>
#include <string>
#include <vector>

struct Metrics {
  bool pmu = false;
  double ns_op = 0, cyc_op = 0, stallfe_op = 0, l1i_op = 0, l2_op = 0,
         inst_op = 0, brmiss_op = 0, ipc = 0;
  bool multiplexed = false;
  int checksum = 0;
};

static volatile int g_sink = 0;

template <bool DoPrefetch>
Metrics measure_variant(const LeafFn *table, const int *idx, size_t n, int K,
                        int lines, int trials, int inner, bool evict) {
  PerfCounters pc;
  std::vector<double> ns, cyc, sfe, l1, l2, ins, brm;
  int checksum = 0;
  bool mux = false;

  // One clean pass to capture the checksum (semantics check).
  checksum = run_sequence<DoPrefetch>(table, idx, n, 12345, K, lines);

  for (int t = 0; t < trials; ++t) {
    if (evict)
      evict_icache_all();
    // light warm of data structures (idx/table metadata) when NOT evicting
    if (!evict && t == 0)
      g_sink += run_sequence<DoPrefetch>(table, idx, n, 1, K, lines);

    double t0 = now_ns();
    pc.start();
    int acc = 7;
    for (int r = 0; r < inner; ++r)
      acc = run_sequence<DoPrefetch>(table, idx, n, acc, K, lines);
    pc.stop();
    double t1 = now_ns();
    g_sink += acc;

    double ops = (double)n * (double)inner;
    ns.push_back((t1 - t0) / ops);

    auto rd = pc.read();
    if (pc.available()) {
      auto get = [&](const char *name) -> double {
        for (auto &r : rd)
          if (r.name == name && r.available) {
            if (r.multiplexed)
              mux = true;
            return (double)r.value;
          }
        return -1.0;
      };
      double c = get("cpu_cycles");
      double s = get("stall_frontend");
      double a = get("l1i_refill");
      double b = get("l2_refill");
      double in = get("inst_retired");
      double br = get("br_mispred_ret");
      if (c >= 0)
        cyc.push_back(c / ops);
      if (s >= 0)
        sfe.push_back(s / ops);
      if (a >= 0)
        l1.push_back(a / ops);
      if (b >= 0)
        l2.push_back(b / ops);
      if (in >= 0)
        ins.push_back(in / ops);
      if (br >= 0)
        brm.push_back(br / ops);
    }
  }

  Metrics m;
  m.checksum = checksum;
  m.ns_op = median(ns);
  m.multiplexed = mux;
  if (!cyc.empty()) {
    m.pmu = true;
    m.cyc_op = median(cyc);
    m.stallfe_op = median(sfe);
    m.l1i_op = median(l1);
    m.l2_op = median(l2);
    m.inst_op = median(ins);
    m.brmiss_op = median(brm);
    if (m.cyc_op > 0)
      m.ipc = m.inst_op / m.cyc_op;
  }
  return m;
}

inline double pct(double base, double opt) {
  if (base == 0)
    return 0.0;
  return 100.0 * (opt - base) / base; // negative = improvement for cost metrics
}

inline void print_compare(const char *scenario, const Footprint &fp, int K,
                          int lines, int trials, int inner, const Metrics &base,
                          const Metrics &pf) {
  printf("\n=== %s ===\n", scenario);
  printf(
      "footprint=%.0f KB  per-leaf~%.0f B  K=%d lines=%d trials=%d inner=%d\n",
      fp.kb, fp.leaf_stride, K, lines, trials, inner);
  if (base.checksum != pf.checksum)
    printf("  !! WARNING: checksum mismatch (%d vs %d) -- variants diverged!\n",
           base.checksum, pf.checksum);
  if (base.pmu && base.multiplexed)
    printf("  (note: PMU counters were multiplexed; values are scaled)\n");

  printf("  %-18s %14s %14s %10s\n", "metric", "baseline", "prefetch",
         "delta%");
  auto row = [&](const char *name, double b, double p, bool lower_is_better) {
    double d = pct(b, p);
    const char *flag = "";
    if (lower_is_better && d <= -2.0)
      flag = "  <-- win";
    if (lower_is_better && d >= 2.0)
      flag = "  (worse)";
    printf("  %-18s %14.3f %14.3f %9.1f%%%s\n", name, b, p, d, flag);
  };

  if (base.pmu) {
    row("cycles/op", base.cyc_op, pf.cyc_op, true);
    row("stall_frontend/op", base.stallfe_op, pf.stallfe_op, true);
    row("l1i_refill/op", base.l1i_op, pf.l1i_op, true);
    row("l2_refill/op", base.l2_op, pf.l2_op, true);
    row("br_mispred/op", base.brmiss_op, pf.brmiss_op, true);
    row("inst_retired/op", base.inst_op, pf.inst_op, false);
    printf("  %-18s %14.3f %14.3f %9.1f%%\n", "IPC", base.ipc, pf.ipc,
           pct(base.ipc, pf.ipc));
  } else {
    printf("  (PMU unavailable -- wall-clock only; FIX CPU FREQUENCY before "
           "trusting this)\n");
  }
  row("ns/op", base.ns_op, pf.ns_op, true);

  printf(
      "  interpretation: a real instruction-prefetch win shows cycles/op AND\n"
      "  stall_frontend/op dropping together while br_mispred/op stays ~flat\n"
      "  (proves a fetch effect, not a misprediction effect).\n");
}
