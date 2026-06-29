// perf_counters.h
// Minimal, dependency-free perf_event_open() wrapper focused on AArch64
// front-end analysis. Opens each counter independently and tolerates failure,
// because mobile cores implement different subsets of the architected PMU
// events (and a little core has far fewer programmable counters than a big one).
//
// Why PMU and not wall-clock? CPU_CYCLES / INST_RETIRED are frequency-invariant,
// so they survive DVFS far better than nanoseconds. STALL_FRONTEND is the single
// most important number here: it is the cycles the front-end could not deliver
// ops, i.e. exactly what instruction prefetch is supposed to reduce.
//
// Permission: requires kernel.perf_event_paranoid to allow user measurement.
//   adb shell   (then, as root if available)
//   echo 1 > /proc/sys/kernel/perf_event_paranoid     # or 0
// On stock/locked devices PMU access may be denied; the harness then falls back
// to wall-clock timing (see microbench.h). exclude_kernel=1 keeps us in the
// least-privileged regime that still works.

#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cerrno>
#endif

// ---- Architected ARMv8-A PMU event numbers (PERF_TYPE_RAW config) ----------
// Not every core implements every event; opens that fail are skipped.
namespace armpmu {
constexpr uint64_t SW_INCR              = 0x0000;
constexpr uint64_t L1I_CACHE_REFILL     = 0x0001;  // L1 I-cache refills (misses)
constexpr uint64_t INST_RETIRED         = 0x0008;
constexpr uint64_t CPU_CYCLES           = 0x0011;
constexpr uint64_t BR_MIS_PRED          = 0x0010;  // speculative mispredicts
constexpr uint64_t L1I_CACHE            = 0x0014;  // L1 I-cache accesses
constexpr uint64_t L2D_CACHE_REFILL     = 0x0017;  // unified-L2 refills (instr too)
constexpr uint64_t BR_RETIRED           = 0x0021;
constexpr uint64_t BR_MIS_PRED_RETIRED  = 0x0022;  // architected branch mispredicts
constexpr uint64_t STALL_FRONTEND       = 0x0023;  // <-- the headline metric
constexpr uint64_t STALL_BACKEND        = 0x0024;
constexpr uint64_t L2I_CACHE            = 0x0027;  // instr-side L2 (if implemented)
constexpr uint64_t L2I_CACHE_REFILL     = 0x0028;  // instr-side L2 refills (if impl.)
}  // namespace armpmu

struct EventSpec {
    std::string name;
    uint32_t    type;
    uint64_t    config;
};

struct CounterReading {
    std::string name;
    bool        available = false;
    uint64_t    value     = 0;     // already scaled for multiplexing
    bool        multiplexed = false;  // true if time_running < time_enabled
};

class PerfCounters {
public:
    // A sensible default set ordered by importance (first ones survive best on
    // counter-starved cores). 6 events fit big cores without multiplexing.
    static std::vector<EventSpec> default_events() {
        return {
            {"cpu_cycles",       PERF_TYPE_RAW, armpmu::CPU_CYCLES},
            {"stall_frontend",   PERF_TYPE_RAW, armpmu::STALL_FRONTEND},
            {"l1i_refill",       PERF_TYPE_RAW, armpmu::L1I_CACHE_REFILL},
            {"l2_refill",        PERF_TYPE_RAW, armpmu::L2D_CACHE_REFILL},
            {"inst_retired",     PERF_TYPE_RAW, armpmu::INST_RETIRED},
            {"br_mispred_ret",   PERF_TYPE_RAW, armpmu::BR_MIS_PRED_RETIRED},
        };
    }

    explicit PerfCounters(std::vector<EventSpec> evs = default_events())
        : specs_(std::move(evs)) {
#if defined(__linux__)
        for (auto& s : specs_) {
            perf_event_attr attr;
            std::memset(&attr, 0, sizeof(attr));
            attr.size           = sizeof(attr);
            attr.type           = s.type;
            attr.config         = s.config;
            attr.disabled       = 1;
            attr.exclude_kernel = 1;
            attr.exclude_hv     = 1;
            attr.read_format    = PERF_FORMAT_TOTAL_TIME_ENABLED |
                                  PERF_FORMAT_TOTAL_TIME_RUNNING;
            long fd = syscall(__NR_perf_event_open, &attr,
                              /*pid=*/0, /*cpu=*/-1, /*group=*/-1, /*flags=*/0UL);
            fds_.push_back(static_cast<int>(fd));
        }
        any_ = false;
        for (int fd : fds_) if (fd >= 0) any_ = true;
#endif
    }

    ~PerfCounters() {
#if defined(__linux__)
        for (int fd : fds_) if (fd >= 0) close(fd);
#endif
    }

    bool available() const { return any_; }

    void start() {
#if defined(__linux__)
        for (int fd : fds_) if (fd >= 0) {
            ioctl(fd, PERF_EVENT_IOC_RESET, 0);
            ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
        }
#endif
    }

    void stop() {
#if defined(__linux__)
        for (int fd : fds_) if (fd >= 0) ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
#endif
    }

    std::vector<CounterReading> read() {
        std::vector<CounterReading> out;
        out.reserve(specs_.size());
#if defined(__linux__)
        for (size_t i = 0; i < specs_.size(); ++i) {
            CounterReading r;
            r.name = specs_[i].name;
            int fd = fds_[i];
            if (fd < 0) { out.push_back(r); continue; }
            struct { uint64_t value, time_enabled, time_running; } buf{};
            ssize_t n = ::read(fd, &buf, sizeof(buf));
            if (n == (ssize_t)sizeof(buf)) {
                r.available = true;
                double v = (double)buf.value;
                if (buf.time_running > 0 && buf.time_running < buf.time_enabled) {
                    r.multiplexed = true;
                    v *= (double)buf.time_enabled / (double)buf.time_running;
                }
                r.value = (uint64_t)v;
            }
            out.push_back(r);
        }
#else
        for (auto& s : specs_) { CounterReading r; r.name = s.name; out.push_back(r); }
#endif
        return out;
    }

private:
    std::vector<EventSpec> specs_;
    std::vector<int>       fds_;
    bool                   any_ = false;
};
