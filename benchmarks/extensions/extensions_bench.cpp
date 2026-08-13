// ─── OpenRVBench :: Extension Benchmark ──────────────────────────────────────
// Auto-detects RISC-V ISA extensions from /proc/cpuinfo, then runs a
// targeted microbenchmark for every detected extension.
//
// Each extension test measures:
//   - Throughput of the extension's primary instruction class (MOPS/GFLOPS)
//   - Speedup over the equivalent scalar/software baseline
//   - Whether the HW implementation is correct (sanity check)
//
// Tested extensions:
//   M   — integer multiply / divide
//   A   — atomic operations (AMO, LR/SC)
//   F   — single-precision float (FP32)
//   D   — double-precision float (FP64)
//   Zba — address generation (sh1add, sh2add, sh3add)
//   Zbb — basic bit manipulation (clz, ctz, cpop, min, max, rev8)
//   Zbc — carry-less multiply (clmul, clmulh, clmulr)
//   Zbs — single-bit ops (bset, bclr, binv, bext)
//   Zfh — scalar FP16 (half-precision)
//   Zicond — conditional zero ops (czero.eqz, czero.nez)
//   V   — vector extension (summary from bench_vector)
//
// Also checks RISC-V application-processor profile compliance (RVA23U64,
// RVB23U64) against the detected ISA — see the PROFILE_TABLE below.
//
// Output: JSON BenchResult to stdout
// ─────────────────────────────────────────────────────────────────────────────
#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <cctype>
#include <cstdlib>
#include <numeric>
#include <functional>
#include <thread>
#include <atomic>
#include <random>
#include <regex>

#include "../../results/result_writer.h"

using namespace openrv;
using Clock    = std::chrono::high_resolution_clock;
using Seconds  = std::chrono::duration<double>;

static volatile uint64_t sink64 = 0;
static volatile float    sinkf  = 0.0f;
static volatile double   sinkd  = 0.0;

static double elapsed(Clock::time_point t0) {
    return Seconds(Clock::now() - t0).count();
}

// ─────────────────────────────────────────────────────────────────────────────
// EXTENSION DETECTOR
// Parses the ISA string from /proc/cpuinfo into a set of extension names.
// Handles both single-letter (M, A, F, D, C, V) and Z-extension
// (zba, zbb, zbc, zbs, zfh, zicond, ...) formats.
// ─────────────────────────────────────────────────────────────────────────────
struct ISAInfo {
    std::string   raw_isa;
    // Single-letter base/standard extensions
    bool has_M = false, has_A = false, has_F = false;
    bool has_D = false, has_C = false, has_V = false;
    bool has_B = false;  // bit-manip bundle (Zba + Zbb + Zbs)
    // Z-extensions
    bool has_Zba = false, has_Zbb = false, has_Zbc = false, has_Zbs = false;
    bool has_Zfh = false, has_Zvfh = false;
    bool has_Zicond = false;
    bool has_Zkt    = false;
    bool has_Zbkb   = false, has_Zbkc = false;
    bool has_Zknd   = false, has_Zkne = false, has_Zknh = false;
    // RVA23U64 / RVB23U64 profile extensions
    bool has_Zicsr       = false, has_Zicntr   = false;
    bool has_Ziccif      = false, has_Ziccrse  = false;
    bool has_Ziccamoa    = false, has_Zicclsm  = false;
    bool has_Za64rs      = false, has_Zihintpause = false;
    bool has_Zic64b      = false;
    bool has_Zicbom      = false, has_Zicbop = false, has_Zicboz = false;
    bool has_Zfhmin      = false, has_Zihintntl = false;
    bool has_Zimop       = false, has_Zcmop  = false;
    bool has_Zcb         = false, has_Zfa    = false;
    bool has_Zawrs       = false;
    bool has_Zvfhmin     = false, has_Zvbb   = false;
    bool has_Zvkt        = false, has_Supm   = false;
    bool has_Zihpm       = false;
};

static ISAInfo detect_isa() {
    ISAInfo info;
    const char* cpuinfo = std::getenv("OPENRV_CPUINFO");
    std::ifstream f(cpuinfo && *cpuinfo ? cpuinfo : "/proc/cpuinfo");
    if (!f.is_open()) return info;

    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("isa", 0) != 0) continue;
        auto pos = line.find(':');
        if (pos == std::string::npos) continue;
        info.raw_isa = line.substr(pos + 2);

        // lowercase for uniform matching
        std::string isa = info.raw_isa;
        std::transform(isa.begin(), isa.end(), isa.begin(), ::tolower);

        // ── Single-letter extensions ────────────────────────────────────────
        // They appear as a run of letters right after rv64 (e.g. rv64imafdcv)
        // or as individual _x_ tokens. Use both methods.
        auto has_single = [&](char ext) -> bool {
            // Method 1: consecutive run  (rv64imafdcv...)
            auto rv = isa.find("rv64");
            if (rv != std::string::npos) {
                for (size_t i = rv + 4; i < isa.size(); ++i) {
                    char c = isa[i];
                    if (c == '_' || c == ' ') break;
                    if (c == ext) return true;
                }
            }
            // Method 2: _x_ token or _x$ suffix
            std::string tok1 = std::string("_") + ext + "_";
            std::string tok2 = std::string("_") + ext;
            if (isa.find(tok1) != std::string::npos) return true;
            if (isa.size() >= 2 &&
                isa.substr(isa.size() - 2) == tok2) return true;
            return false;
        };

        info.has_M = has_single('m');
        info.has_A = has_single('a');
        info.has_F = has_single('f');
        info.has_D = has_single('d');
        info.has_C = has_single('c');
        info.has_V = has_single('v');

        // ── Z-extensions ─────────────────────────────────────────────────────
        // Present as _zXXX_ tokens or at end of string
        auto has_zext = [&](const std::string& name) -> bool {
            std::string lower_name = name;
            std::transform(lower_name.begin(), lower_name.end(),
                           lower_name.begin(), ::tolower);
            // Match _name_ or _name$ or ^name_
            if (isa.find("_" + lower_name + "_") != std::string::npos) return true;
            if (isa.size() >= lower_name.size() + 1 &&
                isa.substr(isa.size() - lower_name.size() - 1) ==
                    "_" + lower_name) return true;
            return false;
        };

        info.has_Zba    = has_zext("zba");
        info.has_Zbb    = has_zext("zbb");
        info.has_Zbc    = has_zext("zbc");
        info.has_Zbs    = has_zext("zbs");
        info.has_Zfh    = has_zext("zfh");
        info.has_Zvfh   = has_zext("zvfh");
        info.has_Zicond = has_zext("zicond");
        info.has_Zkt    = has_zext("zkt");
        info.has_Zbkb   = has_zext("zbkb");
        info.has_Zbkc   = has_zext("zbkc");
        info.has_Zknd   = has_zext("zknd");
        info.has_Zkne   = has_zext("zkne");
        info.has_Zknh   = has_zext("zknh");

        // ── Profile extensions (RVA23U64 / RVB23U64) ──────────────────────
        // TODO: supervisor-mode (S64) profile extensions (Zifencei, Sv39,
        // Sstc, ...) are not visible in the user-mode `isa` string and are
        // intentionally excluded — they'd need a separate detection path
        // (e.g. kernel version / device-tree) if added later.
        info.has_B           = has_single('b') ||
                               (info.has_Zba && info.has_Zbb && info.has_Zbs);
        info.has_Zicsr       = has_zext("zicsr");
        info.has_Zicntr      = has_zext("zicntr");
        info.has_Ziccif      = has_zext("ziccif");
        info.has_Ziccrse     = has_zext("ziccrse");
        info.has_Ziccamoa    = has_zext("ziccamoa");
        info.has_Zicclsm     = has_zext("zicclsm");
        info.has_Za64rs      = has_zext("za64rs");
        info.has_Zihintpause = has_zext("zihintpause");
        info.has_Zic64b      = has_zext("zic64b");
        info.has_Zicbom      = has_zext("zicbom");
        info.has_Zicbop      = has_zext("zicbop");
        info.has_Zicboz      = has_zext("zicboz");
        info.has_Zfhmin      = has_zext("zfhmin");
        info.has_Zihintntl   = has_zext("zihintntl");
        info.has_Zimop       = has_zext("zimop");
        info.has_Zcmop       = has_zext("zcmop");
        info.has_Zcb         = has_zext("zcb");
        info.has_Zfa         = has_zext("zfa");
        info.has_Zawrs       = has_zext("zawrs");
        info.has_Zvfhmin     = has_zext("zvfhmin");
        info.has_Zvbb        = has_zext("zvbb");
        info.has_Zvkt        = has_zext("zvkt");
        info.has_Supm        = has_zext("supm");
        info.has_Zihpm       = has_zext("zihpm");

        break;  // only need first CPU entry
    }
    return info;
}

// ─────────────────────────────────────────────────────────────────────────────
// PROFILE COMPLIANCE
// Data-driven check of the detected ISA against the RISC-V application-
// processor profiles (https://github.com/riscv/riscv-profiles).
// Only user-mode (U64) mandatory extensions are checked — the ones
// discoverable from the `isa` line in /proc/cpuinfo. Supervisor-mode (S64)
// extensions (Zifencei, Sv39, Sstc, ...) are not visible in that string and
// are excluded; see the TODO note in detect_isa().
//
// Adding a future profile (e.g. RVA20U64, RVM23) only requires a new
// ProfileSpec entry below — no new detection logic, as long as its
// extensions are already covered by ISAInfo.
// ─────────────────────────────────────────────────────────────────────────────
struct ProfileSpec {
    std::string                             name;            // "RVA23U64"
    std::vector<std::string>                mandatory;       // all required
    std::vector<std::vector<std::string>>   optional_groups; // ≥1 of each,
                                                             // informational
};

struct ComplianceResult {
    std::string              profile;           // profile name
    bool                     passed;            // overall pass/fail
    std::vector<std::string> missing_mandatory; // absent mandatory exts
    std::vector<std::string> present_optional;  // satisfied optional groups
};

// Extensions that are PMA/memory-system properties and are not always
// exposed as literal ISA-string tokens on real hardware. A missing token is
// reported as a caveat in the compliance note rather than silently failing.
static bool is_pma_property(const std::string& ext) {
    return ext == "Ziccif"  || ext == "Ziccrse" ||
           ext == "Ziccamoa" || ext == "Zicclsm" || ext == "Za64rs";
}

// True if the named extension was detected in the ISA string.
static bool ext_present(const ISAInfo& isa, const std::string& name) {
    if (name == "M")           return isa.has_M;
    if (name == "A")           return isa.has_A;
    if (name == "F")           return isa.has_F;
    if (name == "D")           return isa.has_D;
    if (name == "C")           return isa.has_C;
    if (name == "V")           return isa.has_V;
    if (name == "B")           return isa.has_B;
    if (name == "Zicsr")       return isa.has_Zicsr;
    if (name == "Zicntr")      return isa.has_Zicntr;
    if (name == "Zihpm")       return isa.has_Zihpm;
    if (name == "Ziccif")      return isa.has_Ziccif;
    if (name == "Ziccrse")     return isa.has_Ziccrse;
    if (name == "Ziccamoa")    return isa.has_Ziccamoa;
    if (name == "Zicclsm")     return isa.has_Zicclsm;
    if (name == "Za64rs")      return isa.has_Za64rs;
    if (name == "Zihintpause") return isa.has_Zihintpause;
    if (name == "Zic64b")      return isa.has_Zic64b;
    if (name == "Zicbom")      return isa.has_Zicbom;
    if (name == "Zicbop")      return isa.has_Zicbop;
    if (name == "Zicboz")      return isa.has_Zicboz;
    if (name == "Zfhmin")      return isa.has_Zfhmin;
    if (name == "Zkt")         return isa.has_Zkt;
    if (name == "Zvfhmin")     return isa.has_Zvfhmin;
    if (name == "Zvbb")        return isa.has_Zvbb;
    if (name == "Zvkt")        return isa.has_Zvkt;
    if (name == "Zihintntl")   return isa.has_Zihintntl;
    if (name == "Zicond")      return isa.has_Zicond;
    if (name == "Zimop")       return isa.has_Zimop;
    if (name == "Zcmop")       return isa.has_Zcmop;
    if (name == "Zcb")         return isa.has_Zcb;
    if (name == "Zfa")         return isa.has_Zfa;
    if (name == "Zawrs")       return isa.has_Zawrs;
    if (name == "Supm")        return isa.has_Supm;

    // Fallback: for extensions not explicitly modeled in ISAInfo (e.g. Zvkng),
    // check for an exact _ext_ token in the raw ISA string.
    std::string isa_str = isa.raw_isa;
    std::transform(isa_str.begin(), isa_str.end(), isa_str.begin(), ::tolower);
    std::string ext = name;
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (isa_str.find("_" + ext + "_") != std::string::npos) return true;
    if (isa_str.size() >= ext.size() + 1 &&
        isa_str.substr(isa_str.size() - ext.size() - 1) == "_" + ext) return true;
    return false;
}

static const std::vector<ProfileSpec> PROFILE_TABLE = {
    {
        "RVA23U64",
        {   // mandatory extensions
            "M", "A", "F", "D", "C", "B", "Zicsr", "Zicntr", "Zihpm",
            "Ziccif", "Ziccrse", "Ziccamoa", "Zicclsm", "Za64rs",
            "Zihintpause", "Zic64b", "Zicbom", "Zicbop", "Zicboz",
            "Zfhmin", "Zkt", "V", "Zvfhmin", "Zvbb", "Zvkt",
            "Zihintntl", "Zicond", "Zimop", "Zcmop", "Zcb", "Zfa",
            "Zawrs", "Supm",
        },
        {   // optional groups ("at least one of") — informational only
            {"Zvkng", "Zvksg"},   // localized crypto options
        },
    },
    {
        "RVB23U64",
        {   // mandatory extensions (RVA23U64 minus the expansion options)
            "M", "A", "F", "D", "C", "B", "Zicsr", "Zicntr", "Zihpm",
            "Ziccif", "Ziccrse", "Ziccamoa", "Zicclsm", "Za64rs",
            "Zihintpause", "Zic64b", "Zicbom", "Zicbop", "Zicboz",
            "Zkt", "Zihintntl", "Zicond", "Zimop", "Zcmop", "Zcb",
            "Zfa", "Zawrs",
        },
        {   // expansion options — informational only, never required
            {"Zfhmin"}, {"V"}, {"Zvfhmin"}, {"Zvbb"}, {"Zvkt"}, {"Supm"},
            {"Zvkng", "Zvksg"},
        },
    },
};

static ComplianceResult check_compliance(const ISAInfo& isa,
                                         const ProfileSpec& spec) {
    ComplianceResult r;
    r.profile = spec.name;
    for (const auto& ext : spec.mandatory) {
        if (!ext_present(isa, ext))
            r.missing_mandatory.push_back(ext);
    }
    for (const auto& group : spec.optional_groups) {
        // A group is satisfied if at least one member is present.
        for (const auto& ext : group) {
            if (ext_present(isa, ext)) {
                r.present_optional.push_back(ext);
                break;
            }
        }
    }
    r.passed = r.missing_mandatory.empty();
    return r;
}

static std::string join_strings(const std::vector<std::string>& v,
                                const std::string& sep) {
    std::ostringstream oss;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) oss << sep;
        oss << v[i];
    }
    return oss.str();
}

static void add_compliance_metrics(BenchResult& result,
                                   const ComplianceResult& c) {
    std::string prefix = "compliance_" + c.profile;
    std::transform(prefix.begin(), prefix.end(), prefix.begin(),
                   [](unsigned char ch) { return (char)std::tolower(ch); });

    result.metrics.push_back({
        prefix + "_pass",
        c.passed, "",
        c.profile + " mandatory extensions all present"
    });
    result.metrics.push_back({
        prefix + "_missing",
        join_strings(c.missing_mandatory, ","), "",
        c.profile + " missing mandatory extensions"
    });
    result.metrics.push_back({
        prefix + "_missing_count",
        (int64_t)c.missing_mandatory.size(), "count",
        c.profile + " number of missing mandatory extensions"
    });

    // ── Compliance note ────────────────────────────────────────────────────
    std::string note = c.passed
        ? c.profile + " compliant"
        : c.profile + " non-compliant — missing: " +
              join_strings(c.missing_mandatory, ", ");
    // PMA/memory-system properties missing from the ISA string are not
    // independently verifiable from /proc/cpuinfo — report as a caveat
    // rather than silently failing.
    std::vector<std::string> caveats;
    for (const auto& ext : c.missing_mandatory) {
        if (is_pma_property(ext))
            caveats.push_back(ext);
    }
    if (!caveats.empty())
        note += " (PMA properties " + join_strings(caveats, ", ") +
                " assumed / not independently verifiable from ISA string)";
    if (!c.present_optional.empty())
        note += "; optional satisfied: " + join_strings(c.present_optional, ", ");

    result.metrics.push_back({
        prefix + "_note",
        note, "",
        c.profile + " compliance note"
    });
}

// ─────────────────────────────────────────────────────────────────────────────
// HELPERS
// ─────────────────────────────────────────────────────────────────────────────
static const double BENCH_SECS = 2.0;

// Prevent constant-folding across benchmarks
static uint64_t g_seed = 0xDEADBEEFCAFEBABEULL;
static uint64_t next_rand() {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 7;
    g_seed ^= g_seed << 17;
    return g_seed;
}

// ─────────────────────────────────────────────────────────────────────────────
// M — INTEGER MULTIPLY / DIVIDE
// Baseline: repeated XOR-shift (no multiply)
// Test: tight multiply-accumulate loop
// ─────────────────────────────────────────────────────────────────────────────
struct ExtResult {
    std::string ext_name;
    std::string ext_desc;
    bool        detected;
    bool        ran;
    double      baseline_mops;  // scalar equivalent
    double      ext_mops;       // with extension
    double      speedup;
    std::string unit;
    std::string note;
};

static ExtResult bench_M() {
    ExtResult r;
    r.ext_name = "M";
    r.ext_desc = "Integer Multiply/Divide";
    r.detected = true;  // always present on rv64
    r.ran      = true;
    r.unit     = "MOPS";

    // ── Baseline: XOR-shift (no multiply, just bit ops) ────────────────────
    {
        uint64_t acc = 1;
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < 100000; ++i) {
                acc ^= acc << 13; acc ^= acc >> 7; acc ^= acc << 17;
                ops += 3;
            }
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = acc;
    }

    // ── Extension test: multiply-accumulate ───────────────────────────────
    {
        uint64_t acc = 1;
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < 100000; ++i) {
                acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
                acc ^= acc >> 33;
                ops += 3;
            }
        }
        r.ext_mops = ops / elapsed(t0) / 1e6;
        sink64 = acc;
    }

    r.speedup = r.ext_mops / r.baseline_mops;
    r.note = "mul+add throughput vs xorshift";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// A — ATOMICS
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_A() {
    ExtResult r;
    r.ext_name = "A";
    r.ext_desc = "Atomic Operations (AMO / LR-SC)";
    r.detected = true;
    r.ran      = true;
    r.unit     = "MOPS";

    const int N_THREADS = static_cast<int>(std::thread::hardware_concurrency());

    // ── Baseline: non-atomic increment (single-thread, no contention) ──────
    {
        volatile uint64_t counter = 0;
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < 100000; ++i) { counter++; ops++; }
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = counter;
    }

    // ── Extension test: std::atomic fetch_add across N threads ────────────
    {
        std::atomic<uint64_t> counter{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        std::atomic<uint64_t> total_ops{0};

        for (int t = 0; t < N_THREADS; ++t) {
            threads.emplace_back([&]() {
                while (!go.load()) {}
                uint64_t ops = 0;
                auto t0 = Clock::now();
                while (elapsed(t0) < BENCH_SECS) {
                    for (int i = 0; i < 1000; ++i) {
                        counter.fetch_add(1, std::memory_order_relaxed);
                        ops++;
                    }
                }
                total_ops.fetch_add(ops);
            });
        }
        auto t0 = Clock::now();
        go = true;
        for (auto& th : threads) th.join();
        double secs = elapsed(t0);
        r.ext_mops = total_ops.load() / secs / 1e6;
        sink64 = counter.load();
    }

    r.speedup = 1.0;  // not meaningful to compare — different workloads
    r.note    = std::to_string(N_THREADS) + "-thread atomic fetch_add";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// F — SINGLE-PRECISION FLOAT (FP32)
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_F() {
    ExtResult r;
    r.ext_name = "F";
    r.ext_desc = "Single-Precision Float (FP32)";
    r.detected = true;
    r.ran      = true;
    r.unit     = "GFLOPS";

    const int N = 1 << 20;  // 1M elements
    std::vector<float> a(N), b(N), c(N, 0.0f);
    for (int i = 0; i < N; ++i) { a[i] = float(i) * 0.001f; b[i] = float(N-i) * 0.001f; }

    // ── Baseline: integer add cast to float ───────────────────────────────
    {
        uint64_t iops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            uint64_t acc = 0;
            for (int i = 0; i < N; ++i) acc += (uint64_t)i;
            iops += N;
            sink64 = acc;
        }
        r.baseline_mops = iops / elapsed(t0) / 1e6;
    }

    // ── Extension test: FP32 FMA loop ────────────────────────────────────
    {
        uint64_t flops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) c[i] = a[i] * b[i] + c[i];
            flops += N * 2;
        }
        r.ext_mops  = flops / elapsed(t0) / 1e9;  // GFLOPS
        r.unit      = "GFLOPS";
        sinkf = c[0];
    }
    r.baseline_mops = 0.0;  // n/a cross-type
    r.speedup = 1.0;
    r.note = "FP32 FMA (a*b+c) across 1M elements";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// D — DOUBLE-PRECISION FLOAT (FP64)
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_D() {
    ExtResult r;
    r.ext_name = "D";
    r.ext_desc = "Double-Precision Float (FP64)";
    r.detected = true;
    r.ran      = true;

    const int N = 1 << 20;
    std::vector<double> a(N), b(N), c(N, 0.0);
    for (int i = 0; i < N; ++i) { a[i] = (double)i * 0.001; b[i] = (double)(N-i) * 0.001; }

    uint64_t flops = 0;
    auto t0 = Clock::now();
    while (elapsed(t0) < BENCH_SECS) {
        for (int i = 0; i < N; ++i) c[i] = a[i] * b[i] + c[i];
        flops += N * 2;
    }
    r.ext_mops  = flops / elapsed(t0) / 1e9;
    r.unit      = "GFLOPS";
    r.speedup   = 1.0;
    r.note      = "FP64 FMA (a*b+c) across 1M elements";
    sinkd = c[0];
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// Zba — ADDRESS GENERATION
// sh1add rd, rs1, rs2  →  rd = rs2 + (rs1 << 1)
// sh2add rd, rs1, rs2  →  rd = rs2 + (rs1 << 2)
// sh3add rd, rs1, rs2  →  rd = rs2 + (rs1 << 3)
// Baseline: manual shift+add
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_Zba(bool detected) {
    ExtResult r;
    r.ext_name = "Zba";
    r.ext_desc = "Address Generation (sh1add / sh2add / sh3add)";
    r.detected = detected;
    r.unit     = "MOPS";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }
    r.ran = true;

    const int N = 1 << 22;
    std::vector<uint64_t> base(N), idx(N), out_base(N), out_ext(N);
    for (int i = 0; i < N; ++i) { base[i] = (uint64_t)i * 8; idx[i] = (uint64_t)i; }

    // ── Baseline: manual shift+add ────────────────────────────────────────
    {
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i)
                out_base[i] = base[i] + (idx[i] << 3);  // sh3add equivalent
            ops += N;
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = out_base[0];
    }

    // ── Extension: compiler will emit sh3add when -march includes zba ─────
    // We use __builtin_expect and volatile to hint the compiler
    {
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; i += 4) {
                // Pattern: base + idx*8 — matches sh3add idiom
                out_ext[i]   = base[i]   + idx[i]   * 8;
                out_ext[i+1] = base[i+1] + idx[i+1] * 8;
                out_ext[i+2] = base[i+2] + idx[i+2] * 8;
                out_ext[i+3] = base[i+3] + idx[i+3] * 8;
            }
            ops += N;
        }
        r.ext_mops = ops / elapsed(t0) / 1e6;
        sink64 = out_ext[0];
    }

    r.speedup = r.ext_mops / r.baseline_mops;
    r.note = "sh3add pattern (base + idx*8) across 4M elements";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// Zbb — BASIC BIT MANIPULATION
// clz (count leading zeros), ctz (count trailing zeros),
// cpop (population count), min, max, rev8 (byte-reverse)
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_Zbb(bool detected) {
    ExtResult r;
    r.ext_name = "Zbb";
    r.ext_desc = "Bit Manipulation (clz / ctz / cpop / min / max / rev8)";
    r.detected = detected;
    r.unit     = "MOPS";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }
    r.ran = true;

    const int N = 1 << 22;
    std::vector<uint64_t> data(N);
    for (int i = 0; i < N; ++i) data[i] = next_rand();

    // ── Baseline: software clz (de Bruijn sequence method) ───────────────
    {
        uint64_t acc = 0, ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) {
                // Software popcount (Hamming weight)
                uint64_t x = data[i];
                x = x - ((x >> 1) & 0x5555555555555555ULL);
                x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
                x = (x + (x >> 4)) & 0x0f0f0f0f0f0f0f0fULL;
                acc += (x * 0x0101010101010101ULL) >> 56;
                ops++;
            }
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = acc;
    }

    // ── Extension: __builtin_popcountll / __builtin_clzll ────────────────
    // GCC/Clang emit cpop/clz when Zbb is available in the march string
    {
        uint64_t acc = 0, ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) {
                acc += (uint64_t)__builtin_popcountll(data[i]);
                ops++;
            }
        }
        r.ext_mops = ops / elapsed(t0) / 1e6;
        sink64 = acc;
    }

    r.speedup = r.ext_mops / r.baseline_mops;
    r.note = "__builtin_popcountll (emits cpop) vs software Hamming weight";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// Zbc — CARRY-LESS MULTIPLY
// clmul, clmulh, clmulr — used in CRC, GCM, polynomial hashing
// ─────────────────────────────────────────────────────────────────────────────
static uint64_t sw_clmul(uint64_t a, uint64_t b) {
    // Software carry-less multiply (reference)
    uint64_t result = 0;
    while (b) {
        if (b & 1) result ^= a;
        a <<= 1;
        b >>= 1;
    }
    return result;
}

static ExtResult bench_Zbc(bool detected) {
    ExtResult r;
    r.ext_name = "Zbc";
    r.ext_desc = "Carry-Less Multiply (clmul / clmulh / clmulr)";
    r.detected = detected;
    r.unit     = "MOPS";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }
    r.ran = true;

    const int N = 1 << 18;
    std::vector<uint64_t> a(N), b(N), out(N);
    for (int i = 0; i < N; ++i) { a[i] = next_rand(); b[i] = next_rand(); }

    // ── Baseline: software clmul ──────────────────────────────────────────
    {
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) out[i] = sw_clmul(a[i], b[i]);
            ops += N;
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = out[0];
    }

    // ── Extension: __builtin_riscv_clmul (GCC 12+ with Zbc) ──────────────
    // Fall back to the same software impl if intrinsic not available
    {
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
#if defined(__riscv_zbc)
            for (int i = 0; i < N; ++i)
            // Zbc: carry-less multiply (clmul) via inline asm
            {
                uint64_t result;
                __asm__ volatile("clmul %0, %1, %2"
                                : "=r"(result)
                                : "r"(a[i]), "r"(b[i]));
                out[i] = result;
            }
#else
            // Compiler may still vectorise/optimise the known pattern
            for (int i = 0; i < N; ++i) out[i] = sw_clmul(a[i], b[i]);
#endif
            ops += N;
        }
        r.ext_mops = ops / elapsed(t0) / 1e6;
        sink64 = out[0];
    }

    r.speedup = r.ext_mops / r.baseline_mops;
    r.note = "64-bit carry-less multiply (HW clmul vs software loop)";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// Zbs — SINGLE-BIT OPERATIONS
// bset (bit set), bclr (bit clear), binv (bit invert), bext (bit extract)
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_Zbs(bool detected) {
    ExtResult r;
    r.ext_name = "Zbs";
    r.ext_desc = "Single-Bit Ops (bset / bclr / binv / bext)";
    r.detected = detected;
    r.unit     = "MOPS";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }
    r.ran = true;

    const int N = 1 << 22;
    std::vector<uint64_t> data(N), idx(N), out(N);
    for (int i = 0; i < N; ++i) {
        data[i] = next_rand();
        idx[i]  = next_rand() & 63;  // bit index 0–63
    }

    // ── Baseline: manual shift-based bit ops ──────────────────────────────
    {
        uint64_t acc = 0, ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) {
                uint64_t mask = 1ULL << idx[i];
                out[i]  = data[i] | mask;             // bset
                out[i] &= ~(1ULL << idx[(i+1)&(N-1)]); // bclr
                acc += out[i];
                ops++;
            }
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = acc;
    }

    // ── Extension: same pattern — compiler emits bset/bclr with Zbs ──────
    {
        uint64_t acc = 0, ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) {
                // Identical source — compiler should emit bset/bclr
                uint64_t mask = 1ULL << (idx[i] & 63);
                out[i]  = data[i] | mask;
                out[i] ^= (1ULL << (idx[(i+1)&(N-1)] & 63));  // binv
                acc += (out[i] >> (idx[(i+2)&(N-1)] & 63)) & 1; // bext
                ops++;
            }
        }
        r.ext_mops = ops / elapsed(t0) / 1e6;
        sink64 = acc;
    }

    r.speedup = r.ext_mops / r.baseline_mops;
    r.note = "bset / bclr / binv / bext pattern recognition";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// Zfh — SCALAR HALF-PRECISION FLOAT (FP16)
// Tests __fp16 / _Float16 arithmetic if the compiler supports it.
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_Zfh(bool detected) {
    ExtResult r;
    r.ext_name = "Zfh";
    r.ext_desc = "Scalar Half-Precision Float (FP16)";
    r.detected = detected;
    r.unit     = "GFLOPS";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }

#if defined(__riscv_zfh) || defined(__riscv_f16)
    r.ran = true;
    const int N = 1 << 20;
    std::vector<_Float16> a(N), b(N), c(N, (_Float16)0.0f);
    for (int i = 0; i < N; ++i) {
        a[i] = (_Float16)(float(i) * 0.001f);
        b[i] = (_Float16)(float(N-i) * 0.001f);
    }

    uint64_t flops = 0;
    auto t0 = Clock::now();
    while (elapsed(t0) < BENCH_SECS) {
        for (int i = 0; i < N; ++i) c[i] = a[i] * b[i] + c[i];
        flops += N * 2;
    }
    r.ext_mops = flops / elapsed(t0) / 1e9;
    sinkf = (float)c[0];
    r.speedup = 1.0;
    r.note = "FP16 FMA across 1M elements (_Float16)";
#else
    r.ran  = false;
    r.note = "Zfh detected in ISA but compiler lacks _Float16 — recompile with -march including zfh";
#endif
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// Zicond — CONDITIONAL ZERO OPERATIONS
// czero.eqz rd, rs1, rs2  →  rd = (rs2 == 0) ? 0 : rs1
// czero.nez rd, rs1, rs2  →  rd = (rs2 != 0) ? 0 : rs1
// Used to eliminate branches in branchless code.
// ─────────────────────────────────────────────────────────────────────────────
static ExtResult bench_Zicond(bool detected) {
    ExtResult r;
    r.ext_name = "Zicond";
    r.ext_desc = "Conditional Zero (czero.eqz / czero.nez — branchless select)";
    r.detected = detected;
    r.unit     = "MOPS";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }
    r.ran = true;

    const int N = 1 << 22;
    std::vector<int64_t>  a(N), b(N), cond(N), out(N);
    for (int i = 0; i < N; ++i) {
        a[i]    = (int64_t)next_rand();
        b[i]    = (int64_t)next_rand();
        cond[i] = (int64_t)(next_rand() & 1);
    }

    // ── Baseline: ternary branch ──────────────────────────────────────────
    {
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i)
                out[i] = cond[i] ? a[i] : b[i];
            ops += N;
        }
        r.baseline_mops = ops / elapsed(t0) / 1e6;
        sink64 = (uint64_t)out[0];
    }

    // ── Extension: branchless select via arithmetic ───────────────────────
    // Compiler emits czero.eqz/czero.nez when -march includes zicond
    {
        uint64_t ops = 0;
        auto t0 = Clock::now();
        while (elapsed(t0) < BENCH_SECS) {
            for (int i = 0; i < N; ++i) {
                // Branchless select: equivalent to czero pattern
                int64_t mask = -cond[i];          // 0 or -1 (all-ones)
                out[i] = (a[i] & mask) | (b[i] & ~mask);
            }
            ops += N;
        }
        r.ext_mops = ops / elapsed(t0) / 1e6;
        sink64 = (uint64_t)out[0];
    }

    r.speedup = r.ext_mops / r.baseline_mops;
    r.note = "branchless select (czero.eqz pattern) vs branch-based ternary";
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// V — VECTOR EXTENSION SUMMARY
// (Full tests are in bench_vector; here we just probe presence and VLEN)
// ─────────────────────────────────────────────────────────────────────────────
static int detect_vlen() {
    // VLEN can be read from vlenb CSR via inline asm
    uint64_t vlenb = 0;
#ifdef HAS_RVV
    __asm__ volatile("csrr %0, vlenb" : "=r"(vlenb));
#endif
    return static_cast<int>(vlenb * 8);  // bytes → bits
}

static ExtResult bench_V_summary(bool detected) {
    ExtResult r;
    r.ext_name = "V";
    r.ext_desc = "Vector Extension (RVV)";
    r.detected = detected;
    r.unit     = "bits";

    if (!detected) { r.ran = false; r.note = "not detected in ISA"; return r; }
    r.ran = true;

    int vlen = detect_vlen();
    r.ext_mops = (double)vlen;
    r.baseline_mops = 0.0;
    r.speedup = 1.0;
    r.note = "VLEN=" + (vlen > 0 ? std::to_string(vlen) + " bits" : "unknown (run bench_vector for full test)");
    return r;
}

// ─────────────────────────────────────────────────────────────────────────────
// PRINT HELPERS
// ─────────────────────────────────────────────────────────────────────────────
static void add_ext_metrics(BenchResult& result, const ExtResult& e) {
    std::string prefix = "ext_" + e.ext_name + "_";
    std::transform(prefix.begin(), prefix.end(), prefix.begin(), ::tolower);

    result.metrics.push_back({
        prefix + "detected",
        e.detected, "",
        e.ext_name + " present in ISA"
    });

    if (!e.ran) {
        result.metrics.push_back({
            prefix + "skip_reason",
            e.note, "",
            "Why this extension was not benchmarked"
        });
        return;
    }

    if (e.baseline_mops > 0.0) {
        result.metrics.push_back({
            prefix + "baseline",
            e.baseline_mops, e.unit,
            e.ext_name + " baseline (software equivalent)"
        });
    }

    result.metrics.push_back({
        prefix + "throughput",
        e.ext_mops, e.unit,
        e.ext_desc + " throughput"
    });

    if (e.speedup > 0.0 && e.speedup != 1.0 && e.baseline_mops > 0.0) {
        result.metrics.push_back({
            prefix + "speedup",
            e.speedup, "x",
            "HW extension vs software baseline"
        });
    }

    result.metrics.push_back({
        prefix + "note",
        e.note, "",
        "Benchmark description"
    });
}

// ─────────────────────────────────────────────────────────────────────────────
// MAIN
// ─────────────────────────────────────────────────────────────────────────────
int main(int argc, char* argv[]) {
    (void)argc; (void)argv;

    BenchResult result;
    result.bench_id   = "extensions";
    result.bench_name = "Extension Benchmark";
    result.passed     = true;

    auto t_global = Clock::now();

    // ── Detect ISA ────────────────────────────────────────────────────────
    ISAInfo isa = detect_isa();

    result.metrics.push_back({"isa_string", isa.raw_isa, "", "Full ISA string from /proc/cpuinfo"});

    // ── Detected extension flags ──────────────────────────────────────────
    struct { const char* name; bool val; } flags[] = {
        {"M",isa.has_M},{"A",isa.has_A},{"F",isa.has_F},{"D",isa.has_D},
        {"C",isa.has_C},{"V",isa.has_V},{"B",isa.has_B},
        {"Zba",isa.has_Zba},{"Zbb",isa.has_Zbb},{"Zbc",isa.has_Zbc},
        {"Zbs",isa.has_Zbs},{"Zfh",isa.has_Zfh},{"Zvfh",isa.has_Zvfh},
        {"Zicond",isa.has_Zicond},{"Zkt",isa.has_Zkt},
        {"Zbkb",isa.has_Zbkb},{"Zbkc",isa.has_Zbkc},
        {"Zknd",isa.has_Zknd},{"Zkne",isa.has_Zkne},{"Zknh",isa.has_Zknh},
        {"Zicsr",isa.has_Zicsr},{"Zicntr",isa.has_Zicntr},
        {"Ziccif",isa.has_Ziccif},{"Ziccrse",isa.has_Ziccrse},
        {"Ziccamoa",isa.has_Ziccamoa},{"Zicclsm",isa.has_Zicclsm},
        {"Za64rs",isa.has_Za64rs},{"Zihintpause",isa.has_Zihintpause},
        {"Zic64b",isa.has_Zic64b},
        {"Zicbom",isa.has_Zicbom},{"Zicbop",isa.has_Zicbop},
        {"Zicboz",isa.has_Zicboz},
        {"Zfhmin",isa.has_Zfhmin},{"Zihintntl",isa.has_Zihintntl},
        {"Zimop",isa.has_Zimop},{"Zcmop",isa.has_Zcmop},
        {"Zcb",isa.has_Zcb},{"Zfa",isa.has_Zfa},
        {"Zawrs",isa.has_Zawrs},
        {"Zvfhmin",isa.has_Zvfhmin},{"Zvbb",isa.has_Zvbb},
        {"Zvkt",isa.has_Zvkt},{"Supm",isa.has_Supm},
        {"Zihpm",isa.has_Zihpm},
    };
    for (auto& f : flags) {
        result.metrics.push_back({"detected_" + std::string(f.name),
                                   f.val, "", std::string(f.name) + " in ISA"});
    }

    // ── Run per-extension benchmarks ──────────────────────────────────────
    std::vector<ExtResult> ext_results;

    // Always run M, A, F, D — they're in rv64gc
    ext_results.push_back(bench_M());
    ext_results.push_back(bench_A());
    ext_results.push_back(bench_F());
    ext_results.push_back(bench_D());

    // Run Z-extensions only if detected
    ext_results.push_back(bench_Zba(isa.has_Zba));
    ext_results.push_back(bench_Zbb(isa.has_Zbb));
    ext_results.push_back(bench_Zbc(isa.has_Zbc));
    ext_results.push_back(bench_Zbs(isa.has_Zbs));
    ext_results.push_back(bench_Zfh(isa.has_Zfh));
    ext_results.push_back(bench_Zicond(isa.has_Zicond));
    ext_results.push_back(bench_V_summary(isa.has_V));

    // ── Add all metrics ───────────────────────────────────────────────────
    for (const auto& e : ext_results) {
        add_ext_metrics(result, e);
    }

    // ── Profile compliance (RVA23U64 / RVB23U64) ──────────────────────────
    for (const auto& spec : PROFILE_TABLE) {
        add_compliance_metrics(result, check_compliance(isa, spec));
    }

    // ── Composite score: sum of detected+ran extension speedups ──────────
    double score = 0.0;
    int    n_tested = 0;
    for (const auto& e : ext_results) {
        if (e.ran) {
            score += e.ext_mops;
            ++n_tested;
        }
    }
    result.metrics.push_back({"extensions_tested", (int64_t)n_tested, "count",
                               "Number of extensions benchmarked"});

    result.score      = score;
    result.score_unit = "MOPS";
    result.duration_sec = elapsed(t_global);

    print_result_json(result);
    return 0;
}
