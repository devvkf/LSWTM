// gpu_cpu.hpp — Linux CPU/GPU hardware telemetry collector.
//
// Public interface for gpu_cpu.cpp.  Everything in this header is header-only
// data + declarations; the implementation lives in gpu_cpu.cpp and is linked
// into the library target.
//
// Usage:
//   gpu_cpu::Config cfg = gpu_cpu::Config::host();
//   auto snap = gpu_cpu::Snapshot::collect(cfg);
//   std::cout << gpu_cpu::to_json(snap);
//
// For utilisation percentages, keep a UtilizationTracker between snapshots:
//   gpu_cpu::UtilizationTracker tracker;
//   auto a = tracker.update_tree(snap.cpu);
//   sleep(1);
//   auto b = tracker.update_tree(snap2.cpu);   // b.per_cpu[i].usage_percent
//
// Every path is overridable through Config, making the collector testable
// against fixture trees without touching the host's /proc or /sys.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gpu_cpu {

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct Config {
    std::string proc_root = "/proc";
    std::string sys_root = "/sys";
    std::string lspci_path = "lspci";
    std::vector<std::string> pci_ids_paths;
    std::string intel_gpu_top_path = "intel_gpu_top";
    std::string nvidia_ml_lib = "libnvidia-ml.so.1";

    // Maximum bytes read from a single file.  pci.ids is ~1.4 MiB on modern
    // systems, so the default leaves comfortable headroom.
    std::size_t max_file_bytes = 8u << 20;

    // Standard host configuration.
    static Config host();
};

// ---------------------------------------------------------------------------
// CPU data model
// ---------------------------------------------------------------------------

struct CpuTimes {
    uint64_t user = 0;
    uint64_t nice = 0;
    uint64_t system = 0;
    uint64_t idle = 0;
    uint64_t iowait = 0;
    uint64_t irq = 0;
    uint64_t softirq = 0;
    uint64_t steal = 0;
    uint64_t guest = 0;
    uint64_t guest_nice = 0;
    uint64_t total = 0;
};

struct CacheInfo {
    int level = 0;
    std::string type;                 // "Data", "Instruction", "Unified"
    std::optional<unsigned long long> size_bytes;
    std::string shared_cpu_list;
    std::optional<int> ways_of_associativity;
    std::optional<int> number_of_sets;
    std::optional<int> coherency_line_size;
    std::string id;
};

struct CpuInfo {
    int index = 0;

    // Identity, from /proc/cpuinfo.
    std::string model_name;
    std::string vendor_id;
    int family = 0;
    int model = 0;
    int stepping = 0;
    std::string microcode;
    std::string cache_size_text;
    std::string address_sizes;
    std::string apicid;
    int cpuid_level = 0;
    int clflush_size = 0;
    int cache_alignment = 0;
    bool fpu = false;
    bool wp = false;
    double bogomips = 0.0;
    std::vector<std::string> flags;
    std::vector<std::string> bugs;

    // Topology.
    int physical_id = 0;
    int core_id = 0;
    int siblings = 0;
    int cores_per_package = 0;
    std::vector<int> thread_siblings;
    std::vector<int> core_siblings;
    int package_id = 0;

    // Frequency (kHz).
    std::optional<double> mhz;        // raw "cpu MHz" from cpuinfo
    std::optional<long long> freq_khz;
    std::optional<long long> freq_min_khz;
    std::optional<long long> freq_max_khz;
    std::optional<long long> freq_base_khz;
    std::optional<long long> scaling_min_khz;
    std::optional<long long> scaling_max_khz;
    std::string governor;
    std::string scaling_driver;

    // Raw CPU-time counters, from /proc/stat.
    CpuTimes times;
};

struct CpuCollection {
    std::string model_name;
    std::string vendor_id;
    std::string microcode;
    std::string cache_size_text;
    std::string hardware_model;   // set only when every logical CPU agrees
    int family = 0;
    int model = 0;
    int stepping = 0;

    std::vector<CpuInfo> cpus;
    std::vector<CacheInfo> caches;

    int logical_count = 0;
    int physical_cores = 0;
    int package_count = 0;
    int online_count = 0;
    bool smt_enabled = false;
    std::vector<int> online_cpus;
    std::vector<int> possible_cpus;
    std::vector<int> present_cpus;

    CpuTimes total_times;
};

// ---------------------------------------------------------------------------
// Utilisation
// ---------------------------------------------------------------------------

// A single utilisation reading.  All percentages are 0..100.
struct UsageSample {
    bool valid = false;
    double usage_percent = 0.0;
    double user_percent = 0.0;
    double system_percent = 0.0;
    double iowait_percent = 0.0;
    double irq_percent = 0.0;
    double softirq_percent = 0.0;
    double steal_percent = 0.0;
    double idle_percent = 0.0;
    uint64_t total_delta = 0;

    // Computes the delta between two counter samples.
    static UsageSample delta(const CpuTimes& prev, const CpuTimes& cur) {
        UsageSample s;
        if (cur.total <= prev.total) {
            s.valid = false;
            return s;
        }
        auto diff = [](uint64_t a, uint64_t b) -> uint64_t { return b > a ? b - a : 0; };
        const uint64_t d_total = cur.total - prev.total;
        const uint64_t d_idle = diff(prev.idle, cur.idle) + diff(prev.iowait, cur.iowait);
        const uint64_t d_user = diff(prev.user, cur.user) + diff(prev.nice, cur.nice);
        const uint64_t d_sys = diff(prev.system, cur.system);
        const uint64_t d_irq = diff(prev.irq, cur.irq) + diff(prev.softirq, cur.softirq);
        const uint64_t d_steal = diff(prev.steal, cur.steal);

        s.valid = true;
        s.total_delta = d_total;
        s.idle_percent = 100.0 * static_cast<double>(d_idle) / static_cast<double>(d_total);
        s.user_percent = 100.0 * static_cast<double>(d_user) / static_cast<double>(d_total);
        s.system_percent = 100.0 * static_cast<double>(d_sys) / static_cast<double>(d_total);
        s.iowait_percent = 100.0 * static_cast<double>(diff(prev.iowait, cur.iowait)) / static_cast<double>(d_total);
        s.irq_percent = 100.0 * static_cast<double>(d_irq) / static_cast<double>(d_total);
        s.steal_percent = 100.0 * static_cast<double>(d_steal) / static_cast<double>(d_total);
        double busy = 100.0 - s.idle_percent;
        if (busy < 0.0) busy = 0.0;
        if (busy > 100.0) busy = 100.0;
        s.usage_percent = busy;
        return s;
    }
};

struct CpuUsageTree {
    bool valid = false;
    UsageSample total;
    std::vector<UsageSample> per_cpu;
};

struct Snapshot;

// Tracks CPU counters between snapshots.  Not thread-safe; one tracker per
// consumer is the intended use.
class UtilizationTracker {
public:
    // Feeds a freshly-collected snapshot; returns the aggregate sample.
    UsageSample update(const Snapshot& snap);

    // Feeds a CPU collection and returns aggregate + per-CPU samples.
    CpuUsageTree update_tree(const CpuCollection& now);

    // Records counters without producing a sample (first call / resync).
    void prime(const CpuCollection& now);

    void reset();

private:
    std::optional<CpuTimes> m_prev;
    std::optional<std::vector<CpuInfo>> m_tree_prev;
    CpuTimes m_tree_total_prev;
};

// ---------------------------------------------------------------------------
// GPU data model
// ---------------------------------------------------------------------------

struct TempSensor {
    std::string label;
    int index = 0;
    double celsius = 0.0;
    long long millidegrees = 0;
};

struct GpuInfo {
    bool available = false;

    // PCI identity.
    unsigned int pci_vendor_id = 0;
    unsigned int pci_device_id = 0;
    std::string pci_slot;

    // Human-readable model name (pci.ids, lspci, or NVML).
    std::string model_name;
    std::string vendor;    // "amd" / "intel" / "nvidia" / vendor from pci.ids
    std::string driver;    // amdgpu / i915 / xe / nvidia / ...
    std::string backend;   // "amd" / "intel" / "nvidia" / "virtual" / "unknown"

    // PCIe link state.
    int pcie_gen_current = 0;
    int pcie_gen_max = 0;
    int pcie_width_current = 0;
    int pcie_width_max = 0;
    std::string link_speed_string;
    std::string max_link_speed_string;

    // Telemetry.
    double utilization_percent = 0.0;
    double memory_utilization_percent = 0.0;
    int core_clock_mhz = 0;
    int core_clock_max_mhz = 0;
    int memory_clock_mhz = 0;

    uint64_t vram_total_bytes = 0;
    uint64_t vram_used_bytes = 0;
    uint64_t vram_free_bytes = 0;
    uint64_t gtt_total_bytes = 0;
    uint64_t gtt_used_bytes = 0;

    std::optional<double> temperature_celsius;
    std::vector<TempSensor> temperatures;
    int fan_rpm = 0;
    int fan_percent = 0;
    double power_watts = 0.0;

    // sysfs path of the hwmon device used for temperatures/fans, if any.
    std::string hwmon_path;
};

// ---------------------------------------------------------------------------
// Snapshot
// ---------------------------------------------------------------------------

struct Snapshot {
    uint64_t timestamp_ns = 0;
    uint64_t monotonic_ns = 0;
    CpuCollection cpu;
    std::vector<GpuInfo> gpus;

    // Collects a full snapshot from the configured roots.
    static Snapshot collect(const Config& cfg = Config::host());
};

// ---------------------------------------------------------------------------
// Serialisation
// ---------------------------------------------------------------------------

std::string to_json(const CpuCollection& cpu);
std::string to_json(const GpuInfo& gpu);
std::string to_json(const Snapshot& snap);
std::string to_json(const UsageSample& u);
std::string to_json(const CpuUsageTree& tree);

// One-line human-readable rendering, mostly for logging and tests.
std::string to_human_summary(const GpuInfo& g);

// Parses a captured `intel_gpu_top -J` sample (or its plain table form) and
// returns the Render/3D busy percentage.  Exposed for tests and for callers
// that already run the tool themselves.
std::optional<double> parse_intel_gpu_top_sample(const std::string& text);

} // namespace gpu_cpu
