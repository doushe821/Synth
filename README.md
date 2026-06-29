# Instruction-prefetch (PRFM PLI) feasibility harness — / L2

Synthetic microbenchmarks to decide whether **software instruction prefetch**
(`PRFM PLIL2KEEP`, style) is worth researching on your mobile target. The
guiding idea is yours: the hardware branch predictor + fetch-directed prefetcher
already do the job for *sequential, target-stable* control flow, so the only
place we can win is **control flow that is known ahead of time from data but
whose targets are scattered and overflow the BTB / I-cache.** The harness is
built to isolate exactly that quadrant — and to include honest negative controls
where hardware should already win.

## Files
- `prefetch.h` — the  `PRFM PLI` primitives (L1/L2/L3, KEEP/STRM). Note: the
  compiler's `__builtin_prefetch` emits a *data* prefetch and will **not** work.
- `perf_counters.h` — `perf_event_open` PMU wrapper for the front-end events.
- `microbench.h` — stamped leaf functions, the measured kernel, affinity, stats.
- `report.h` — runs baseline vs prefetch, takes medians, prints the comparison.
- `bench_callchain.cpp` — **primary experiment** (scattered call chain + sweep).
- `bench_interp.cpp` — **bytecode-interpreter dispatch** (indirect, cold tail).

## Build
```bash
# On the device, or cross-compile for it. -O2, not -Oz (the machine outliner at
# -Oz can merge code and distort the footprint). Do NOT enable ICF.
clang++ -O2 -std=c++17 -march=armv8-a bench_callchain.cpp -o bench_callchain
clang++ -O2 -std=c++17 -march=armv8-a bench_interp.cpp   -o bench_interp
```
Tune the synthetic code to your cache hierarchy at compile time:
```bash
# bigger/smaller leaves and more/fewer of them (footprint = leaves * leaf size):
clang++ -O2 -std=c++17 -march=armv8-a -DLEAF_REPS=256 -DKMAX=2048 \
        bench_callchain.cpp -o bench_callchain
```

**Verify the real instruction prefetch is actually emitted** (the single most
important sanity check):
```bash
aarch64-linux-gnu-objdump -d bench_callchain | grep -i 'prfm.*pli'
# expect lines like:  prfm  plil2keep, [x9]
```
If you see `pldl2keep` instead of `plil2keep`, something replaced the PLI with a
data prefetch — stop and fix it.

## Run on a mobile device
Mobile is the hard part; DVFS, big.LITTLE, and thermals will wreck naive timing.

1. **Pin to a big core.** Find the big cluster, then pass `--cpu N`:
   ```bash
   adb shell cat /sys/devices/system/cpu/cpu*/cpufreq/cpuinfo_max_freq  # big = highest
   adb push bench_callchain /data/local/tmp/ && adb shell chmod +x /data/local/tmp/bench_callchain
   adb shell /data/local/tmp/bench_callchain --cpu 7 --order random --sweep
   ```
2. **Pin the frequency (root).** Otherwise even cycle counts drift as the core
   changes voltage/frequency points mid-run:
   ```bash
   echo performance > /sys/devices/system/cpu/cpu7/cpufreq/scaling_governor
   # or lock: echo <freq> > .../scaling_setspeed   (after setting governor=userspace)
   ```
3. **Enable user PMU access (root).** Without it you fall back to wall-clock:
   ```bash
   echo 1 > /proc/sys/kernel/perf_event_paranoid   # 0 if 1 is not enough
   ```
4. **Fight thermal throttling.** Keep runs short, let the device cool between
   sweeps, repeat, and trust the **medians** the harness reports (not means).

## What to look for
The harness reports per-executed-leaf medians. **`cycles/op` and
`stall_frontend/op` are the headline.** Prefer them over `ns/op` because they are
frequency-invariant.

A *genuine* instruction-prefetch win looks like all of these together:
- `cycles/op` ↓ and `stall_frontend/op` ↓ **at the same time**;
- `l2_refill/op` (and/or `l1i_refill/op`) ↓ — the misses you hid;
- `inst_retired/op` slightly **↑** (you added the PRFM + the index load) while
  cycles drop anyway → **IPC ↑**: more work, less time;
- `br_mispred/op` **≈ flat** — this is the proof you reduced a *fetch* stall and
  not a *misprediction* stall. If mispredicts move a lot, you are measuring the
  predictor, not the prefetcher.

### The decisive experiment: footprint sweep
```bash
./bench_callchain --cpu 7 --order random --sweep
```
- `order=identity` (run it too: `--order identity`) is the **negative control** —
  sequential execution over contiguous code. Hardware already wins here, so
  prefetch should show ~0% or slightly negative. If it shows a big "win", your
  measurement is leaking (likely DCE/inlining — re-check the `objdump`).
- `order=random` is the candidate. Sweep the footprint and watch where the win
  *appears*. It should turn on roughly once the footprint passes your **L1I**,
  and grow as it passes **L2** (your stated target), because then the PRFM is
  hiding the longer L2←L3/DRAM fill. That crossover point is the real result.

### Indirect-dispatch experiment
```bash
./bench_interp --cpu 7 --leaves 1024 --proglen 200000 --skew zipf --zipf-s 1.1
```
- `--skew zipf` is the realistic VM/interpreter case: a few hot handlers (HW
  caches those fine) plus a cold tail (where prefetch should pay). Compare to
  `--skew uniform` (maximal pressure) to bound the effect.

### Tuning that changes the answer
- `--K` (lookahead): too small → prefetch lands too late; too large → it gets
  evicted before use. Sweep it (e.g. 1..6) and report the best.
- `--lines`: 1–2 usually suffices because once you're inside a contiguous leaf the
  HW next-line prefetcher takes over; the discontinuity is only at the call edge.
- `PLIL2STRM` vs `PLIL2KEEP`: try `prefetch_i_l2_strm` for touch-once sequences to
  avoid L2 pollution.

## Decision criterion
- If even in the favorable regime (scattered targets, footprint ≥ your L2) the
  `cycles/op` improvement is only low single digits, the optimization is probably
  **not worth it** on this core — its FDIP is likely already deep enough.
- If you see ~10–30%+ in a regime whose footprint/CFG resembles your real app,
  it's **worth researching**; the -inserted version (PC-relative target, no
  index load) will do at least this well since it removes the load this harness
  pays for.

## Honesty / caveats (read before trusting any number)
- **Synthetic ≈ optimistic.** Real apps rarely have control flow this cleanly
  "known ahead but scattered." **Before** investing, profile the *real* workload:
  ```bash
  simpleperf stat -e stall_frontend,l1i_cache_refill,l2d_cache_refill,instructions,cpu-cycles -- <app>
  ```
  If `stall_frontend` is a small fraction of cycles on the real app, instruction
  prefetch *cannot* help much there no matter what this harness says.
- The kernel pays a **data load** to find each target that  would not — so
  results here are a conservative lower bound on the achievable win.
- L2 on most mobile cores is **unified**, so instruction-fetch refills often show
  under `l2d_cache_refill` (0x17). The harness reads `l2i_*` too but those events
  aren't implemented on every core; missing counters are skipped gracefully.
- Don't enable linker **ICF**; don't build at **-Oz**; keep leaves **noinline**.
  All three are already arranged for, but a stray flag can silently fold or inline
  the code under test and collapse the footprint.
- This isolates *steady-state* by default (warm-up + medians). Use `--evict` to
  study cold first-touch instead; the two regimes can give different verdicts.
