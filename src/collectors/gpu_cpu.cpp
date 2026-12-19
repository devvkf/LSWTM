// gpu_cpu.cpp — self-contained Linux hardware telemetry collector.
//
// Reads CPU identity (model, stepping, cache geometry, per-core frequency and
// utilisation) from /proc/cpuinfo, /proc/stat and /sys/devices/system/cpu, and
// GPU identity/telemetry (PCI model name, PCIe generation and lane width,
// VRAM, clocks, fans, temperatures) across AMD, Intel and NVIDIA hardware.
//
// No external daemon is required.  NVIDIA support is loaded lazily through
// dlopen("libnvidia-ml.so.1"), so the library compiles and runs on machines
// that have never had an NVIDIA driver installed.
//
// All sysfs/procfs roots are injectable, which makes the whole collector
// testable against fixture trees.
//
// Typical consumer:
//   gpu_cpu::Config cfg = gpu_cpu::Config::host();
//   auto snap = gpu_cpu::Snapshot::collect(cfg);
//   std::string json = gpu_cpu::to_json(snap);
//   gpu_cpu::UtilizationTracker tracker;
//   tracker.update_tree(snap.cpu);              // prime the counters
//   auto tree = tracker.update_tree(next.cpu);  // tree.per_cpu[i].usage_percent
//
// Threading: Snapshot::collect() and the JSON helpers are re-entrant (the
// only shared state is a mutex-protected NVML handle cache).  A
// UtilizationTracker is stateful and must be confined to one thread.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "gpu_cpu.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace gpu_cpu {

// ---------------------------------------------------------------------------
// Small string / filesystem helpers
// ---------------------------------------------------------------------------

namespace {

std::string trim(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r' || s[b] == '\f' || s[b] == '\v'))
        ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r' || s[e - 1] == '\f' || s[e - 1] == '\v'))
        --e;
    return std::string(s.substr(b, e - b));
}

std::string to_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool ends_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

// Reads a whole (small) file into a string.  Returns false on failure.
bool read_file(const std::string& path, std::string& out, std::size_t max_bytes = (8u << 20)) {
    out.clear();
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[8192];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > max_bytes) break;
    }
    ::close(fd);
    return true;
}

// Reads a small file and trims surrounding whitespace.
std::optional<std::string> read_text(const std::string& path) {
    std::string s;
    if (!read_file(path, s)) return std::nullopt;
    std::string t = trim(s);
    if (t.empty()) return std::nullopt;
    return t;
}

bool file_exists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

bool is_dir(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return false;
    return S_ISDIR(st.st_mode);
}

std::optional<long long> parse_ll(const std::string& s, int base = 10) {
    if (s.empty()) return std::nullopt;
    errno = 0;
    char* end = nullptr;
    long long v = std::strtoll(s.c_str(), &end, base);
    if (errno != 0 || end == s.c_str()) return std::nullopt;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') ++end;
    if (*end != '\0') return std::nullopt;
    return v;
}

std::optional<double> parse_double(const std::string& s) {
    if (s.empty()) return std::nullopt;
    errno = 0;
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (errno != 0 || end == s.c_str()) return std::nullopt;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') ++end;
    if (*end != '\0') return std::nullopt;
    return v;
}

std::optional<long long> read_ll(const std::string& path, int base = 10) {
    auto t = read_text(path);
    if (!t) return std::nullopt;
    return parse_ll(*t, base);
}

// Splits "1,3,5-7" style CPU lists.
std::vector<int> parse_cpu_list(const std::string& s) {
    std::vector<int> out;
    // Kernels emit comma-separated lists ("0,1,4-7"); some sysfs files use
    // space-separated ids ("0 1").  Accept both.
    std::string normalised = s;
    for (char& c : normalised) {
        if (c == ' ' || c == '\t' || c == '\n') c = ',';
    }
    std::stringstream ss(normalised);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        tok = trim(tok);
        if (tok.empty()) continue;
        auto dash = tok.find('-');
        if (dash == std::string::npos) {
            auto v = parse_ll(tok);
            if (v && *v >= 0) out.push_back(static_cast<int>(*v));
        } else {
            auto a = parse_ll(tok.substr(0, dash));
            auto b = parse_ll(tok.substr(dash + 1));
            if (a && b && *a >= 0 && *b >= *a && *b - *a < 4096) {
                for (long long i = *a; i <= *b; ++i) out.push_back(static_cast<int>(i));
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> list_dir(const std::string& path) {
    std::vector<std::string> out;
    DIR* d = ::opendir(path.c_str());
    if (!d) return out;
    while (struct dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        out.push_back(n);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::string basename_of(const std::string& path) {
    auto pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

std::string dirname_of(const std::string& path) {
    auto pos = path.find_last_of('/');
    if (pos == std::string::npos) return ".";
    if (pos == 0) return "/";
    return path.substr(0, pos);
}

std::string join_path(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

// Reads a symlink target, relative to the link's directory.
std::optional<std::string> read_symlink_abs(const std::string& path) {
    char buf[4096];
    ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return std::nullopt;
    buf[n] = '\0';
    std::string target(buf, static_cast<size_t>(n));
    if (target.empty() || target[0] == '/') return target;
    return join_path(dirname_of(path), target);
}

// One line of a /proc/cpuinfo-style or uevent-style key/value file.
struct KvLine {
    std::string key;
    std::string value;
};

std::vector<KvLine> parse_kv_lines(const std::string& text) {
    std::vector<KvLine> out;
    std::stringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        if (line.empty()) continue;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        out.push_back({trim(line.substr(0, colon)), trim(line.substr(colon + 1))});
    }
    return out;
}

std::optional<std::string> kv_lookup(const std::vector<KvLine>& kv, const std::string& key) {
    for (const auto& l : kv) {
        if (l.key == key) return l.value;
    }
    return std::nullopt;
}

// Accepts both sysfs ("48K", "12288K") and cpuinfo ("12288 KB") spellings.
std::optional<unsigned long long> parse_cache_size(const std::string& s) {
    std::string t = trim(s);
    if (t.empty()) return std::nullopt;
    unsigned long long mult = 1;
    // Strip an optional trailing "B" from "KB"/"MB"/"GB".
    if (t.size() >= 2 && std::toupper(static_cast<unsigned char>(t.back())) == 'B' &&
        std::isalpha(static_cast<unsigned char>(t[t.size() - 2]))) {
        t.pop_back();
    }
    char suffix = static_cast<char>(std::toupper(static_cast<unsigned char>(t.back())));
    if (suffix == 'K') mult = 1024ULL;
    else if (suffix == 'M') mult = 1024ULL * 1024ULL;
    else if (suffix == 'G') mult = 1024ULL * 1024ULL * 1024ULL;
    if (mult != 1) t.pop_back();
    auto v = parse_ll(trim(t));
    if (!v || *v < 0) return std::nullopt;
    return static_cast<unsigned long long>(*v) * mult;
}

std::string format_double(double v, int precision) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", precision, v);
    return std::string(buf);
}

// PCIe generation from the string the kernel prints for a link speed.
// The kernel reports either "16.0 GT/s PCIe" (current_link_speed) or, on some
// older drivers, an explicit "Gen4" suffix.
int pcie_gen_from_speed_string(const std::string& s) {
    std::string l = to_lower(s);
    if (auto pos = l.find("gen"); pos != std::string::npos) {
        auto d = parse_ll(l.substr(pos + 3));
        if (d && *d >= 1 && *d <= 9) return static_cast<int>(*d);
    }
    auto gts = l.find("gt/s");
    if (gts == std::string::npos) return 0;
    size_t end = gts;
    while (end > 0 && std::isspace(static_cast<unsigned char>(l[end - 1]))) --end;
    size_t start = end;
    while (start > 0 && (std::isdigit(static_cast<unsigned char>(l[start - 1])) || l[start - 1] == '.')) --start;
    auto v = parse_double(l.substr(start, end - start));
    if (!v) return 0;
    // Per-lane transfer rates defined by the PCI-SIG.
    if (*v < 3.0) return 1;   // 2.5 GT/s
    if (*v < 6.0) return 2;   // 5.0 GT/s
    if (*v < 12.0) return 3;  // 8.0 GT/s
    if (*v < 24.0) return 4;  // 16.0 GT/s
    if (*v < 48.0) return 5;  // 32.0 GT/s
    return 6;                 // 64.0 GT/s
}

} // namespace

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

Config Config::host() {
    Config c;
    c.proc_root = "/proc";
    c.sys_root = "/sys";
    c.lspci_path = "lspci";
    c.pci_ids_paths = {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids",
                       "/usr/share/pci.ids", "/var/lib/pciutils/pci.ids"};
    c.intel_gpu_top_path = "intel_gpu_top";
    c.nvidia_ml_lib = "libnvidia-ml.so.1";
    return c;
}

// ---------------------------------------------------------------------------
// CpuCollection
// ---------------------------------------------------------------------------

namespace {

struct RawCpuBlock {
    int index = -1;
    std::vector<KvLine> kv;
};

// Splits /proc/cpuinfo into per-processor blocks.
std::vector<RawCpuBlock> parse_cpuinfo_blocks(const std::string& text) {
    std::vector<RawCpuBlock> blocks;
    RawCpuBlock cur;
    bool have_any = false;
    std::stringstream ss(text);
    std::string line;
    auto flush = [&]() {
        if (have_any) blocks.push_back(cur);
        cur = RawCpuBlock{};
        have_any = false;
    };
    while (std::getline(ss, line)) {
        if (trim(line).empty()) {
            flush();
            continue;
        }
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = trim(line.substr(0, colon));
        std::string val = trim(line.substr(colon + 1));
        cur.kv.push_back({key, val});
        if (key == "processor") {
            if (auto v = parse_ll(val)) cur.index = static_cast<int>(*v);
            have_any = true;
        } else {
            have_any = true;
        }
    }
    flush();
    return blocks;
}

void read_cpuinfo(const Config& cfg, CpuCollection& out) {
    std::string text;
    if (!read_file(join_path(cfg.proc_root, "cpuinfo"), text)) return;
    auto blocks = parse_cpuinfo_blocks(text);
    for (auto& b : blocks) {
        CpuInfo info;
        info.index = b.index >= 0 ? b.index : 0;
        if (auto v = kv_lookup(b.kv, "model name")) info.model_name = *v;
        if (auto v = kv_lookup(b.kv, "vendor_id")) info.vendor_id = *v;
        if (auto v = kv_lookup(b.kv, "cpu family")) if (auto n = parse_ll(*v)) info.family = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "model")) if (auto n = parse_ll(*v)) info.model = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "stepping")) if (auto n = parse_ll(*v)) info.stepping = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "microcode")) info.microcode = *v;
        if (auto v = kv_lookup(b.kv, "cpu MHz")) if (auto n = parse_double(*v)) info.mhz = *n;
        if (auto v = kv_lookup(b.kv, "cache size")) info.cache_size_text = *v;
        if (auto v = kv_lookup(b.kv, "physical id")) if (auto n = parse_ll(*v)) info.physical_id = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "core id")) if (auto n = parse_ll(*v)) info.core_id = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "siblings")) if (auto n = parse_ll(*v)) info.siblings = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "cpu cores")) if (auto n = parse_ll(*v)) info.cores_per_package = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "apicid")) info.apicid = *v;
        if (auto v = kv_lookup(b.kv, "flags")) {
            std::stringstream fs(*v);
            std::string f;
            while (fs >> f) info.flags.push_back(f);
        }
        if (auto v = kv_lookup(b.kv, "bugs")) {
            std::stringstream fs(*v);
            std::string f;
            while (fs >> f) info.bugs.push_back(f);
        }
        if (auto v = kv_lookup(b.kv, "address sizes")) info.address_sizes = *v;
        if (auto v = kv_lookup(b.kv, "bogomips")) if (auto n = parse_double(*v)) info.bogomips = *n;
        if (auto v = kv_lookup(b.kv, "fpu")) info.fpu = (*v == "yes");
        if (auto v = kv_lookup(b.kv, "clflush size")) if (auto n = parse_ll(*v)) info.clflush_size = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "cache_alignment")) if (auto n = parse_ll(*v)) info.cache_alignment = static_cast<int>(*n);
        if (auto v = kv_lookup(b.kv, "wp")) info.wp = (*v == "yes");
        if (auto v = kv_lookup(b.kv, "cpuid level")) if (auto n = parse_ll(*v)) info.cpuid_level = static_cast<int>(*n);

        if (out.cpus.empty()) {
            out.model_name = info.model_name;
            out.vendor_id = info.vendor_id;
            out.family = info.family;
            out.model = info.model;
            out.stepping = info.stepping;
            out.microcode = info.microcode;
            out.cache_size_text = info.cache_size_text;
        }
        out.cpus.push_back(std::move(info));
    }
    out.logical_count = static_cast<int>(out.cpus.size());
}

void read_cpu_cache(const Config& cfg, CpuCollection& out) {
    const std::string cpu0 = join_path(join_path(cfg.sys_root, "devices/system/cpu"), "cpu0/cache");
    std::vector<CacheInfo> caches;

    for (const auto& entry : list_dir(cpu0)) {
        if (!starts_with(entry, "index")) continue;
        std::string base = join_path(cpu0, entry);
        CacheInfo c;
        if (auto v = read_ll(join_path(base, "level"))) c.level = static_cast<int>(*v);
        if (auto v = read_text(join_path(base, "type"))) c.type = *v;
        if (auto v = read_text(join_path(base, "size"))) c.size_bytes = parse_cache_size(*v);
        if (auto v = read_text(join_path(base, "shared_cpu_list"))) c.shared_cpu_list = *v;
        if (auto v = read_ll(join_path(base, "ways_of_associativity"))) c.ways_of_associativity = static_cast<int>(*v);
        if (auto v = read_ll(join_path(base, "number_of_sets"))) c.number_of_sets = static_cast<int>(*v);
        if (auto v = read_ll(join_path(base, "coherency_line_size"))) c.coherency_line_size = static_cast<int>(*v);
        if (auto v = read_text(join_path(base, "id"))) c.id = *v;
        caches.push_back(std::move(c));
    }
    if (!caches.empty()) out.caches = std::move(caches);

    // Fall back to the "cache size" field in cpuinfo (last-level cache size),
    // which is the only thing older kernels expose.
    if (out.caches.empty() && !out.cache_size_text.empty()) {
        if (auto sz = parse_cache_size(out.cache_size_text)) {
            CacheInfo c;
            c.level = 3;
            c.type = "Unified";
            c.size_bytes = *sz;
            c.shared_cpu_list = "0-" + std::to_string(std::max(0, out.logical_count - 1));
            out.caches.push_back(std::move(c));
        }
    }
}

void read_cpu_sysfs(const Config& cfg, CpuCollection& out) {
    const std::string base = join_path(cfg.sys_root, "devices/system/cpu");
    if (auto v = read_text(join_path(base, "online"))) {
        out.online_cpus = parse_cpu_list(*v);
        out.online_count = static_cast<int>(out.online_cpus.size());
    }
    if (auto v = read_text(join_path(base, "possible"))) {
        out.possible_cpus = parse_cpu_list(*v);
    }
    if (auto v = read_text(join_path(base, "present"))) {
        out.present_cpus = parse_cpu_list(*v);
    }

    // Per-CPU topology and cpufreq.  Policy directories are the authoritative
    // source for a frequency: on kernels using the "intel_pstate" driver a
    // policy can cover more than one CPU, and the per-CPU symlink is optional.
    std::map<int, std::string> policy_for_cpu;
    const std::string cpufreq = join_path(base, "cpufreq");
    for (const auto& entry : list_dir(cpufreq)) {
        if (!starts_with(entry, "policy")) continue;
        std::string pdir = join_path(cpufreq, entry);
        if (auto v = read_text(join_path(pdir, "affected_cpus"))) {
            for (int c : parse_cpu_list(*v)) policy_for_cpu[c] = pdir;
        }
    }

    for (int n = 0; n < static_cast<int>(out.cpus.size()); ++n) {
        CpuInfo& cpu = out.cpus[n];
        const std::string cdir = join_path(base, "cpu" + std::to_string(n));

        // Topology (preferred over cpuinfo, which is empty on some kernels).
        if (auto v = read_ll(join_path(cdir, "topology/core_id"))) cpu.core_id = static_cast<int>(*v);
        if (auto v = read_ll(join_path(cdir, "topology/physical_package_id"))) cpu.physical_id = static_cast<int>(*v);
        if (auto v = read_text(join_path(cdir, "topology/thread_siblings_list"))) {
            cpu.thread_siblings = parse_cpu_list(*v);
            cpu.siblings = static_cast<int>(cpu.thread_siblings.size());
        }
        if (auto v = read_text(join_path(cdir, "topology/core_siblings_list"))) {
            cpu.core_siblings = parse_cpu_list(*v);
        }
        // Frequency.
        const std::string fdir = join_path(cdir, "cpufreq");
        std::string policy_dir;
        if (auto it = policy_for_cpu.find(n); it != policy_for_cpu.end()) policy_dir = it->second;
        else if (is_dir(fdir)) policy_dir = fdir;

        auto cur_freq = read_ll(join_path(policy_dir, "scaling_cur_freq"));
        if (!cur_freq) cur_freq = read_ll(join_path(policy_dir, "cpuinfo_cur_freq"));
        if (cur_freq) cpu.freq_khz = *cur_freq;
        if (auto v = read_ll(join_path(policy_dir, "cpuinfo_max_freq"))) cpu.freq_max_khz = *v;
        if (auto v = read_ll(join_path(policy_dir, "cpuinfo_min_freq"))) cpu.freq_min_khz = *v;
        if (auto v = read_ll(join_path(policy_dir, "base_frequency"))) cpu.freq_base_khz = *v;
        if (auto v = read_text(join_path(policy_dir, "scaling_governor"))) cpu.governor = *v;
        if (auto v = read_text(join_path(policy_dir, "scaling_driver"))) cpu.scaling_driver = *v;
        if (auto v = read_ll(join_path(policy_dir, "scaling_max_freq"))) cpu.scaling_max_khz = *v;
        if (auto v = read_ll(join_path(policy_dir, "scaling_min_freq"))) cpu.scaling_min_khz = *v;

        // ACPI CPPC's nominal_freq is in MHz and only used when cpufreq is
        // absent (e.g. some ARM/virtualised systems).
        if (!cpu.freq_base_khz) {
            if (auto v = read_ll(join_path(cdir, "acpi_cppc/nominal_freq"))) cpu.freq_base_khz = *v * 1000;
        }
        if (!cpu.freq_khz && cpu.mhz) {
            cpu.freq_khz = static_cast<long long>(std::llround(*cpu.mhz * 1000.0));
        }
    }

    // "hardware" summary: a model name that every logical CPU agrees on.
    if (!out.cpus.empty()) {
        bool all_same = true;
        for (const auto& c : out.cpus) {
            if (c.model_name != out.cpus.front().model_name) { all_same = false; break; }
        }
        if (all_same) out.hardware_model = out.cpus.front().model_name;
    }

    // Unique physical cores.
    std::vector<std::pair<int, int>> pkgs;
    for (const auto& c : out.cpus) pkgs.emplace_back(c.physical_id, c.core_id);
    std::sort(pkgs.begin(), pkgs.end());
    pkgs.erase(std::unique(pkgs.begin(), pkgs.end()), pkgs.end());
    out.physical_cores = static_cast<int>(pkgs.size());
    if (out.physical_cores > 0) out.smt_enabled = out.logical_count > out.physical_cores;
    out.package_count = 0;
    {
        std::vector<int> p;
        for (const auto& c : out.cpus) p.push_back(c.physical_id);
        std::sort(p.begin(), p.end());
        p.erase(std::unique(p.begin(), p.end()), p.end());
        out.package_count = static_cast<int>(p.size());
    }
}

void read_cpu_stat(const Config& cfg, CpuCollection& out) {
    std::string text;
    if (!read_file(join_path(cfg.proc_root, "stat"), text)) return;
    std::stringstream ss(text);
    std::string line;
    std::map<int, CpuTimes> per_cpu;
    while (std::getline(ss, line)) {
        if (!starts_with(line, "cpu")) continue;
        std::istringstream is(line);
        std::string tag;
        is >> tag;
        std::vector<unsigned long long> v;
        unsigned long long x;
        while (is >> x) v.push_back(x);
        if (v.size() < 4) continue;
        CpuTimes t;
        t.user = v[0];
        t.nice = v[1];
        t.system = v[2];
        t.idle = v[3];
        if (v.size() > 4) t.iowait = v[4];
        if (v.size() > 5) t.irq = v[5];
        if (v.size() > 6) t.softirq = v[6];
        if (v.size() > 7) t.steal = v[7];
        if (v.size() > 8) t.guest = v[8];
        if (v.size() > 9) t.guest_nice = v[9];
        // Linux already includes guest and guest_nice in user and nice.
        // Exclude those fields from the total to avoid double-counting them.
        t.total = 0;
        for (size_t i = 0; i < std::min<size_t>(v.size(), 8); ++i) t.total += v[i];
        if (tag == "cpu") {
            out.total_times = t;
        } else {
            auto idx = parse_ll(tag.substr(3));
            if (idx && *idx >= 0) per_cpu[static_cast<int>(*idx)] = t;
        }
    }
    for (auto& c : out.cpus) {
        auto it = per_cpu.find(c.index);
        if (it == per_cpu.end() && c.index < static_cast<int>(per_cpu.size())) {
            // Some fixtures/containers key by position rather than by number.
            it = per_cpu.find(c.index);
        }
        if (it != per_cpu.end()) c.times = it->second;
    }
}

// ---------------------------------------------------------------------------
// Utilisation
// ---------------------------------------------------------------------------

} // namespace


namespace {

UsageSample make_usage(const CpuTimes& prev, const CpuTimes& cur, bool have_prev) {
    UsageSample s;
    if (!have_prev) {
        s.valid = true;
        return s;
    }
    UsageSample d = UsageSample::delta(prev, cur);
    s.valid = d.valid;
    s.usage_percent = d.usage_percent;
    s.user_percent = d.user_percent;
    s.system_percent = d.system_percent;
    s.iowait_percent = d.iowait_percent;
    s.irq_percent = d.irq_percent;
    s.softirq_percent = d.softirq_percent;
    s.steal_percent = d.steal_percent;
    s.idle_percent = d.idle_percent;
    s.total_delta = d.total_delta;
    return s;
}

} // namespace

// ---------------------------------------------------------------------------
// PCI / GPU discovery
// ---------------------------------------------------------------------------

namespace {

struct PciDevice {
    std::string slot;       // "0000:00:02.0"
    std::string sysfs_dir;  // /sys/bus/pci/devices/0000:00:02.0
    unsigned int vendor = 0;
    unsigned int device = 0;
    unsigned int subsystem_vendor = 0;
    unsigned int subsystem_device = 0;
    unsigned int pci_class = 0;
    int revision = -1;
    std::string driver;
};

std::optional<unsigned int> parse_hex_id(const std::string& s) {
    std::string t = trim(s);
    if (t.empty()) return std::nullopt;
    if (starts_with(to_lower(t), "0x")) t = t.substr(2);
    auto v = parse_ll(t, 16);
    if (!v || *v < 0) return std::nullopt;
    return static_cast<unsigned int>(*v);
}

bool is_display_class(unsigned int cls) {
    // PCI class 0x03 == display controller (VGA, XGA, 3D, other).
    return (cls >> 16) == 0x03;
}

std::vector<PciDevice> enumerate_pci(const Config& cfg) {
    std::vector<PciDevice> out;
    const std::string base = join_path(cfg.sys_root, "bus/pci/devices");
    for (const auto& slot : list_dir(base)) {
        std::string dir = join_path(base, slot);
        if (!is_dir(dir)) continue;
        PciDevice d;
        d.slot = slot;
        d.sysfs_dir = dir;
        if (auto v = read_text(join_path(dir, "vendor"))) if (auto h = parse_hex_id(*v)) d.vendor = *h;
        if (auto v = read_text(join_path(dir, "device"))) if (auto h = parse_hex_id(*v)) d.device = *h;
        if (auto v = read_text(join_path(dir, "subsystem_vendor"))) if (auto h = parse_hex_id(*v)) d.subsystem_vendor = *h;
        if (auto v = read_text(join_path(dir, "subsystem_device"))) if (auto h = parse_hex_id(*v)) d.subsystem_device = *h;
        if (auto v = read_text(join_path(dir, "class"))) if (auto h = parse_hex_id(*v)) d.pci_class = *h;
        if (auto v = read_text(join_path(dir, "revision"))) if (auto h = parse_hex_id(*v)) d.revision = static_cast<int>(*h);
        if (auto v = read_symlink_abs(join_path(dir, "driver"))) d.driver = basename_of(*v);
        if (d.driver.empty()) {
            // uevent DRIVER=... is present even when the driver link is missing.
            std::string ue;
            if (read_file(join_path(dir, "uevent"), ue)) {
                for (const auto& kv : parse_kv_lines(ue)) {
                    if (kv.key == "DRIVER") d.driver = kv.value;
                }
            }
        }
        if (d.vendor == 0 && d.device == 0) continue;
        out.push_back(std::move(d));
    }
    return out;
}

// --- pci.ids ---------------------------------------------------------------

struct PciIdsEntry {
    std::string vendor_name;
    std::string device_name;
    std::string subsystem_name;
};

// Parses the canonical format:
//   10de  NVIDIA Corporation
//   \t2684  AD102 [GeForce RTX 4090]
//   \t\t147d 10de  ...
class PciIdDb {
public:
    void load_file(const std::string& path, std::size_t max_bytes = (8u << 20)) {
        std::string text;
        if (!read_file(path, text, max_bytes)) return;
        std::stringstream ss(text);
        std::string line;
        std::string cur_vendor, cur_device;
        unsigned int cur_vendor_id = 0, cur_device_id = 0;
        while (std::getline(ss, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (line[0] == 'C') { // device class section, stop parsing IDs
                break;
            }
            if (line[0] != '\t') {
                // Vendor line: "10de  NVIDIA Corporation"
                auto sp = line.find_first_of(" \t");
                if (sp == std::string::npos) continue;
                auto id = parse_hex_id(line.substr(0, sp));
                if (!id) continue;
                cur_vendor_id = *id;
                cur_vendor = trim(line.substr(sp));
                cur_device_id = 0;
                cur_device.clear();
                vendors_[cur_vendor_id] = cur_vendor;
            } else if (line.size() > 1 && line[1] != '\t') {
                auto sp = line.find_first_of(" \t", 1);
                if (sp == std::string::npos) continue;
                auto id = parse_hex_id(line.substr(1, sp - 1));
                if (!id) continue;
                cur_device_id = *id;
                cur_device = trim(line.substr(sp));
                devices_[{cur_vendor_id, cur_device_id}] = cur_device;
            } else {
                // Subsystem: "\t\t<subdev>  <subvendor>  name"
                if (cur_vendor_id == 0 || cur_device_id == 0) continue;
                std::istringstream is(line.substr(2));
                std::string a, b;
                is >> a >> b;
                std::string name;
                std::getline(is, name);
                name = trim(name);
                auto sub_dev = parse_hex_id(a);
                auto sub_ven = parse_hex_id(b);
                if (!sub_dev || !sub_ven || name.empty()) continue;
                subsystems_[{cur_vendor_id, cur_device_id, *sub_ven, *sub_dev}] = name;
            }
        }
        loaded_ = true;
    }

    bool loaded() const { return loaded_; }

    std::optional<std::string> vendor_name(unsigned int v) const {
        auto it = vendors_.find(v);
        if (it == vendors_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<std::string> device_name(unsigned int v, unsigned int d) const {
        auto it = devices_.find({v, d});
        if (it == devices_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<std::string> subsystem_name(unsigned int v, unsigned int d, unsigned int sv, unsigned int sd) const {
        auto it = subsystems_.find({v, d, sv, sd});
        if (it == subsystems_.end()) return std::nullopt;
        return it->second;
    }

private:
    bool loaded_ = false;
    std::map<unsigned int, std::string> vendors_;
    std::map<std::pair<unsigned int, unsigned int>, std::string> devices_;
    std::map<std::tuple<unsigned int, unsigned int, unsigned int, unsigned int>, std::string> subsystems_;
};

PciIdDb load_pci_ids(const Config& cfg) {
    PciIdDb db;
    for (const auto& p : cfg.pci_ids_paths) {
        if (file_exists(p)) {
            db.load_file(p, cfg.max_file_bytes);
            if (db.loaded()) break;
        }
    }
    return db;
}

const PciIdDb& pci_ids() {
    static std::once_flag once;
    static PciIdDb db;
    std::call_once(once, []() { db = load_pci_ids(Config::host()); });
    return db;
}

std::optional<std::string> run_command(const std::string& cmd) {
    // Deliberately simple: we only ever run a fixed command name (no shell).
    FILE* p = ::popen(cmd.c_str(), "r");
    if (!p) return std::nullopt;
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = ::fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    int rc = ::pclose(p);
    if (rc != 0) return std::nullopt;
    return out;
}

// Parses "0000:00:02.0 VGA compatible controller: Intel ... (rev 04)".
struct LspciEntry {
    std::string slot;
    std::string class_name;
    std::string device_name;
};

std::vector<LspciEntry> parse_lspci(const std::string& text) {
    std::vector<LspciEntry> out;
    std::stringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        line = trim(line);
        if (line.empty()) continue;
        LspciEntry e;
        size_t pos = 0;
        // Slot is the first whitespace-delimited token.
        while (pos < line.size() && !std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;
        e.slot = line.substr(0, pos);
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;
        auto colon = line.find(':', pos);
        if (colon == std::string::npos) continue;
        e.class_name = trim(line.substr(pos, colon - pos));
        e.device_name = trim(line.substr(colon + 1));
        out.push_back(std::move(e));
    }
    return out;
}

std::optional<std::string> lspci_model(const Config& cfg, const std::string& slot) {
    if (cfg.lspci_path.empty()) return std::nullopt;
    auto out = run_command(cfg.lspci_path + " -s " + slot + " 2>/dev/null");
    if (!out) return std::nullopt;
    for (const auto& e : parse_lspci(*out)) {
        if (e.slot == slot) return e.device_name;
    }
    return std::nullopt;
}

// --- DRM / GPU nodes -------------------------------------------------------

struct DrmCard {
    std::string card_path;   // /sys/class/drm/card1
    std::string device_path; // .../card1/device  (PCI device dir, maybe via symlink)
    std::string card_name;   // "card1"
    std::string driver;
};

std::vector<DrmCard> enumerate_drm_cards(const Config& cfg) {
    std::vector<DrmCard> out;
    const std::string base = join_path(cfg.sys_root, "class/drm");
    for (const auto& name : list_dir(base)) {
        if (!starts_with(name, "card")) continue;
        // Skip connectors such as "card1-DP-1".
        if (name.find('-') != std::string::npos) continue;
        std::string card = join_path(base, name);
        std::string dev = join_path(card, "device");
        if (!is_dir(dev)) continue;
        DrmCard d;
        d.card_path = card;
        d.card_name = name;
        d.device_path = dev;
        if (auto v = read_symlink_abs(join_path(dev, "driver"))) d.driver = basename_of(*v);
        if (d.driver.empty()) {
            std::string ue;
            if (read_file(join_path(dev, "uevent"), ue)) {
                for (const auto& kv : parse_kv_lines(ue))
                    if (kv.key == "DRIVER") d.driver = kv.value;
            }
        }
        out.push_back(std::move(d));
    }
    return out;
}

// Reads a PCIe link attribute.  Returns 0 when the kernel reports "Unknown"
// (common for integrated GPUs and virtualised hosts).
int read_link_width(const std::string& dir, const std::string& file) {
    auto v = read_ll(join_path(dir, file));
    if (!v || *v < 0) return 0;
    return static_cast<int>(*v);
}

struct PcieLink {
    int gen_current = 0;
    int gen_max = 0;
    int width_current = 0;
    int width_max = 0;
    std::string speed_string;
    std::string max_speed_string;
};

PcieLink read_pcie_link(const std::string& dev_dir) {
    PcieLink l;
    if (auto v = read_text(join_path(dev_dir, "current_link_speed"))) {
        l.speed_string = *v;
        l.gen_current = pcie_gen_from_speed_string(*v);
    }
    if (auto v = read_text(join_path(dev_dir, "max_link_speed"))) {
        l.max_speed_string = *v;
        l.gen_max = pcie_gen_from_speed_string(*v);
    }
    l.width_current = read_link_width(dev_dir, "current_link_width");
    l.width_max = read_link_width(dev_dir, "max_link_width");
    return l;
}

// --- hwmon -----------------------------------------------------------------

struct HwmonDevice {
    std::string path;
    std::string name;
};

std::vector<HwmonDevice> enumerate_hwmon(const std::string& parent) {
    std::vector<HwmonDevice> out;
    const std::string base = join_path(parent, "hwmon");
    for (const auto& name : list_dir(base)) {
        HwmonDevice h;
        h.path = join_path(base, name);
        h.name = read_text(join_path(h.path, "name")).value_or("");
        out.push_back(std::move(h));
    }
    return out;
}

// Reads every tempN_input in a hwmon device and associates it with its label.
std::vector<TempSensor> read_temperatures(const std::string& hwmon_path) {
    std::vector<TempSensor> out;
    if (hwmon_path.empty()) return out;
    std::map<std::string, std::string> labels;
    for (const auto& f : list_dir(hwmon_path)) {
        if (starts_with(f, "temp") && ends_with(f, "_label")) {
            std::string idx = f.substr(4, f.size() - 4 - 6);
            if (auto v = read_text(join_path(hwmon_path, f))) labels[idx] = *v;
        }
    }
    for (const auto& f : list_dir(hwmon_path)) {
        if (!starts_with(f, "temp") || !ends_with(f, "_input")) continue;
        std::string idx = f.substr(4, f.size() - 4 - 6);
        auto v = read_ll(join_path(hwmon_path, f));
        if (!v) continue;
        TempSensor t;
        t.index = static_cast<int>(idx.empty() ? 0 : (parse_ll(idx) ? *parse_ll(idx) : 0));
        t.label = labels.count(idx) ? labels[idx] : ("temp" + idx);
        // hwmon reports millidegrees Celsius.
        t.millidegrees = *v;
        t.celsius = static_cast<double>(*v) / 1000.0;
        out.push_back(std::move(t));
    }
    std::sort(out.begin(), out.end(), [](const TempSensor& a, const TempSensor& b) {
        return a.index < b.index;
    });
    return out;
}

// Reads fanN_input (RPM).  Returns the first fan found.
std::optional<int> read_fan_rpm(const std::string& hwmon_path) {
    if (hwmon_path.empty()) return std::nullopt;
    for (const auto& f : list_dir(hwmon_path)) {
        if (!starts_with(f, "fan") || !ends_with(f, "_input")) continue;
        if (auto v = read_ll(join_path(hwmon_path, f))) return static_cast<int>(*v);
    }
    return std::nullopt;
}

// --- intel_gpu_top fallback ------------------------------------------------

} // namespace

// Consume one sample of `intel_gpu_top` text output.  The tool emits a
// human-readable (or -J JSON) table; we only need the "Render/3D" busy figure.
//   intel_gpu_top [-J]:
//   {"period":{...},"engines":{"Render/3D/0":{"busy":12.34,...}},...}
// or the plain table:
//   Render/3D/0            12.34  0.00 ...
std::optional<double> parse_intel_gpu_top_sample(const std::string& text) {
    if (text.empty()) return std::nullopt;

    // JSON mode: {"engines":{"Render/3D/0":{"busy":12.3,...}}, ...}.  Prefer
    // the Render/3D engine and fall back to the first "busy" figure.
    const std::string key = "\"busy\":";
    auto read_busy_after = [&](size_t at) -> std::optional<double> {
        auto colon = text.find(':', at);
        if (colon == std::string::npos) return std::nullopt;
        size_t i = colon + 1;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        size_t j = i;
        while (j < text.size() && (std::isdigit(static_cast<unsigned char>(text[j])) || text[j] == '.')) ++j;
        if (j == i) return std::nullopt;
        return parse_double(text.substr(i, j - i));
    };
    if (auto render = text.find("Render/3D"); render != std::string::npos) {
        if (auto busy = text.find(key, render); busy != std::string::npos) {
            if (auto v = read_busy_after(busy)) return v;
        }
    }
    if (auto busy = text.find(key); busy != std::string::npos) {
        if (auto v = read_busy_after(busy)) return v;
    }
    // Relaxed spelling (space before the colon, as some versions emit).
    if (auto busy = text.find("\"busy\""); busy != std::string::npos) {
        if (auto v = read_busy_after(busy)) return v;
    }

    // Plain table: "Render/3D/0   12.34 ..." — take the first numeric column
    // following the engine name.
    std::stringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        auto p = line.find("Render/3D");
        if (p == std::string::npos) continue;
        std::istringstream is(line.substr(p));
        std::string name;
        is >> name;
        double busy = 0;
        if (is >> busy) return busy;
    }
    return std::nullopt;
}

namespace {

// Runs `intel_gpu_top -J -s 1 -n 1` (one sample, no daemon) and parses it.
std::optional<double> intel_gpu_top_busy(const Config& cfg) {
    if (cfg.intel_gpu_top_path.empty()) return std::nullopt;
    auto out = run_command(cfg.intel_gpu_top_path + " -J -s 1 -n 1 2>/dev/null");
    if (!out) return std::nullopt;
    return parse_intel_gpu_top_sample(*out);
}

// --- NVIDIA/NVML via dlopen ------------------------------------------------

// Minimal NVML ABI declarations (we never link against the library).
namespace nvml {

using nvmlReturn_t = int;
using nvmlDevice_t = void*;
using nvmlPciInfo_t = struct {
    char busId[32];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busIdLegacy[16];
    unsigned int pciDeviceIdLegacy;
    unsigned int pciSubSystemIdLegacy;
};
using nvmlUtilization_t = struct { unsigned int gpu; unsigned int memory; };
using nvmlMemory_t = struct { unsigned long long total; unsigned long long free; unsigned long long used; };

constexpr nvmlReturn_t NVML_SUCCESS = 0;

struct Nvml {
    void* handle = nullptr;
    const char* (*ErrorString)(nvmlReturn_t) = nullptr;
    nvmlReturn_t (*Init)(void) = nullptr;
    nvmlReturn_t (*Shutdown)(void) = nullptr;
    nvmlReturn_t (*DeviceGetCount)(unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetHandleByIndex)(unsigned int, nvmlDevice_t*) = nullptr;
    nvmlReturn_t (*DeviceGetName)(nvmlDevice_t, char*, unsigned int) = nullptr;
    nvmlReturn_t (*DeviceGetPciInfo)(nvmlDevice_t, nvmlPciInfo_t*) = nullptr;
    nvmlReturn_t (*DeviceGetUtilizationRates)(nvmlDevice_t, nvmlUtilization_t*) = nullptr;
    nvmlReturn_t (*DeviceGetMemoryInfo)(nvmlDevice_t, nvmlMemory_t*) = nullptr;
    nvmlReturn_t (*DeviceGetTemperature)(nvmlDevice_t, unsigned int, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetFanSpeed)(nvmlDevice_t, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetClockInfo)(nvmlDevice_t, unsigned int, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetPowerUsage)(nvmlDevice_t, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetCurrPcieLinkGeneration)(nvmlDevice_t, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetCurrPcieLinkWidth)(nvmlDevice_t, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetMaxPcieLinkGeneration)(nvmlDevice_t, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetMaxPcieLinkWidth)(nvmlDevice_t, unsigned int*) = nullptr;
    nvmlReturn_t (*DeviceGetMemoryInfo_v2)(nvmlDevice_t, void*) = nullptr; // best effort
    nvmlReturn_t (*DeviceGetArchitecture)(nvmlDevice_t, unsigned int*) = nullptr;

    bool ok() const { return handle != nullptr && Init && DeviceGetCount && DeviceGetHandleByIndex; }
};

std::mutex g_nvml_mutex;
std::map<std::string, Nvml> g_nvml_cache;

template <typename Fn>
Fn sym(void* h, const char* name) {
    return reinterpret_cast<Fn>(dlsym(h, name));
}

const Nvml& nvml_instance(const std::string& lib) {
    std::lock_guard<std::mutex> lock(g_nvml_mutex);
    auto cached = g_nvml_cache.find(lib);
    if (cached != g_nvml_cache.end()) return cached->second;

    Nvml result;
    std::vector<std::string> candidates;
    if (!lib.empty()) candidates.push_back(lib);
    if (lib.empty() || lib == "libnvidia-ml.so.1") {
        candidates.push_back("libnvidia-ml.so.1");
        candidates.push_back("libnvidia-ml.so");
    }
    for (const auto& name : candidates) {
        void* h = dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!h) continue;
        Nvml n;
        n.handle = h;
        n.ErrorString = sym<decltype(n.ErrorString)>(h, "nvmlErrorString");
        n.Init = sym<decltype(n.Init)>(h, "nvmlInit_v2");
        if (!n.Init) n.Init = sym<decltype(n.Init)>(h, "nvmlInit");
        n.Shutdown = sym<decltype(n.Shutdown)>(h, "nvmlShutdown");
        n.DeviceGetCount = sym<decltype(n.DeviceGetCount)>(h, "nvmlDeviceGetCount_v2");
        if (!n.DeviceGetCount) n.DeviceGetCount = sym<decltype(n.DeviceGetCount)>(h, "nvmlDeviceGetCount");
        n.DeviceGetHandleByIndex = sym<decltype(n.DeviceGetHandleByIndex)>(h, "nvmlDeviceGetHandleByIndex_v2");
        if (!n.DeviceGetHandleByIndex) n.DeviceGetHandleByIndex = sym<decltype(n.DeviceGetHandleByIndex)>(h, "nvmlDeviceGetHandleByIndex");
        n.DeviceGetName = sym<decltype(n.DeviceGetName)>(h, "nvmlDeviceGetName");
        n.DeviceGetPciInfo = sym<decltype(n.DeviceGetPciInfo)>(h, "nvmlDeviceGetPciInfo_v3");
        if (!n.DeviceGetPciInfo) n.DeviceGetPciInfo = sym<decltype(n.DeviceGetPciInfo)>(h, "nvmlDeviceGetPciInfo");
        n.DeviceGetUtilizationRates = sym<decltype(n.DeviceGetUtilizationRates)>(h, "nvmlDeviceGetUtilizationRates");
        n.DeviceGetMemoryInfo = sym<decltype(n.DeviceGetMemoryInfo)>(h, "nvmlDeviceGetMemoryInfo");
        n.DeviceGetTemperature = sym<decltype(n.DeviceGetTemperature)>(h, "nvmlDeviceGetTemperature");
        n.DeviceGetFanSpeed = sym<decltype(n.DeviceGetFanSpeed)>(h, "nvmlDeviceGetFanSpeed");
        n.DeviceGetClockInfo = sym<decltype(n.DeviceGetClockInfo)>(h, "nvmlDeviceGetClockInfo");
        n.DeviceGetPowerUsage = sym<decltype(n.DeviceGetPowerUsage)>(h, "nvmlDeviceGetPowerUsage");
        n.DeviceGetCurrPcieLinkGeneration = sym<decltype(n.DeviceGetCurrPcieLinkGeneration)>(h, "nvmlDeviceGetCurrPcieLinkGeneration");
        n.DeviceGetCurrPcieLinkWidth = sym<decltype(n.DeviceGetCurrPcieLinkWidth)>(h, "nvmlDeviceGetCurrPcieLinkWidth");
        n.DeviceGetMaxPcieLinkGeneration = sym<decltype(n.DeviceGetMaxPcieLinkGeneration)>(h, "nvmlDeviceGetMaxPcieLinkGeneration");
        n.DeviceGetMaxPcieLinkWidth = sym<decltype(n.DeviceGetMaxPcieLinkWidth)>(h, "nvmlDeviceGetMaxPcieLinkWidth");
        n.DeviceGetMemoryInfo_v2 = sym<decltype(n.DeviceGetMemoryInfo_v2)>(h, "nvmlDeviceGetMemoryInfo_v2");
        n.DeviceGetArchitecture = sym<decltype(n.DeviceGetArchitecture)>(h, "nvmlDeviceGetArchitecture");
        if (!n.ok()) {
            dlclose(h);
            continue;
        }
        if (n.Init() != NVML_SUCCESS) {
            dlclose(h);
            continue;
        }
        result = n;
        break;
    }
    auto inserted = g_nvml_cache.emplace(lib, result);
    return inserted.first->second;
}

constexpr unsigned int NVML_TEMPERATURE_GPU = 0;
constexpr unsigned int NVML_CLOCK_GRAPHICS = 0;
constexpr unsigned int NVML_CLOCK_SM = 1;
constexpr unsigned int NVML_CLOCK_MEM = 2;
constexpr unsigned int NVML_CLOCK_VIDEO = 3;

} // namespace nvml

// Fills GPU telemetry fields from NVML for the device whose PCI bus id matches
// `slot` (e.g. "0000:01:00.0").  Returns true when a matching device was found.
bool fill_from_nvml(const nvml::Nvml& n, GpuInfo& gpu) {
    if (!n.ok()) return false;
    unsigned int count = 0;
    if (n.DeviceGetCount(&count) != nvml::NVML_SUCCESS) return false;
    for (unsigned int i = 0; i < count; ++i) {
        nvml::nvmlDevice_t dev = nullptr;
        if (n.DeviceGetHandleByIndex(i, &dev) != nvml::NVML_SUCCESS || !dev) continue;

        std::string bus_id;
        if (n.DeviceGetPciInfo) {
            nvml::nvmlPciInfo_t pci{};
            if (n.DeviceGetPciInfo(dev, &pci) == nvml::NVML_SUCCESS) bus_id = pci.busId;
        }
        // NVML reports "00000000:01:00.0"; sysfs uses "0000:01:00.0".
        auto normalise_bus = [](std::string s) {
            auto p = s.find(':');
            if (p != std::string::npos && p > 4) s = s.substr(p - 4);
            return s;
        };
        if (!bus_id.empty() && !gpu.pci_slot.empty() &&
            normalise_bus(bus_id) != gpu.pci_slot) continue;

        if (n.DeviceGetName) {
            char name[256] = {0};
            if (n.DeviceGetName(dev, name, sizeof(name)) == nvml::NVML_SUCCESS && name[0])
                gpu.model_name = trim(name);
        }
        if (n.DeviceGetUtilizationRates) {
            nvml::nvmlUtilization_t u{};
            if (n.DeviceGetUtilizationRates(dev, &u) == nvml::NVML_SUCCESS) {
                gpu.utilization_percent = static_cast<double>(u.gpu);
                gpu.memory_utilization_percent = static_cast<double>(u.memory);
            }
        }
        if (n.DeviceGetMemoryInfo) {
            nvml::nvmlMemory_t m{};
            if (n.DeviceGetMemoryInfo(dev, &m) == nvml::NVML_SUCCESS) {
                gpu.vram_total_bytes = m.total;
                gpu.vram_used_bytes = m.used;
                gpu.vram_free_bytes = m.free;
            }
        }
        if (n.DeviceGetTemperature) {
            unsigned int t = 0;
            if (n.DeviceGetTemperature(dev, nvml::NVML_TEMPERATURE_GPU, &t) == nvml::NVML_SUCCESS) {
                gpu.temperature_celsius = static_cast<double>(t);
                TempSensor ts;
                ts.label = "GPU";
                ts.index = 0;
                ts.celsius = static_cast<double>(t);
                ts.millidegrees = static_cast<long long>(t) * 1000;
                gpu.temperatures.push_back(ts);
            }
        }
        if (n.DeviceGetFanSpeed) {
            unsigned int f = 0;
            if (n.DeviceGetFanSpeed(dev, &f) == nvml::NVML_SUCCESS) {
                // NVML reports a percentage; keep it alongside any RPM we have.
                gpu.fan_percent = static_cast<int>(f);
            }
        }
        if (n.DeviceGetClockInfo) {
            unsigned int clk = 0;
            if (n.DeviceGetClockInfo(dev, nvml::NVML_CLOCK_GRAPHICS, &clk) == nvml::NVML_SUCCESS)
                gpu.core_clock_mhz = static_cast<int>(clk);
            if (n.DeviceGetClockInfo(dev, nvml::NVML_CLOCK_MEM, &clk) == nvml::NVML_SUCCESS)
                gpu.memory_clock_mhz = static_cast<int>(clk);
        }
        if (n.DeviceGetPowerUsage) {
            unsigned int milliwatts = 0;
            if (n.DeviceGetPowerUsage(dev, &milliwatts) == nvml::NVML_SUCCESS)
                gpu.power_watts = static_cast<double>(milliwatts) / 1000.0;
        }
        if (n.DeviceGetCurrPcieLinkGeneration) {
            unsigned int gen = 0;
            if (n.DeviceGetCurrPcieLinkGeneration(dev, &gen) == nvml::NVML_SUCCESS && gen)
                gpu.pcie_gen_current = static_cast<int>(gen);
        }
        if (n.DeviceGetCurrPcieLinkWidth) {
            unsigned int w = 0;
            if (n.DeviceGetCurrPcieLinkWidth(dev, &w) == nvml::NVML_SUCCESS && w)
                gpu.pcie_width_current = static_cast<int>(w);
        }
        if (n.DeviceGetMaxPcieLinkGeneration) {
            unsigned int gen = 0;
            if (n.DeviceGetMaxPcieLinkGeneration(dev, &gen) == nvml::NVML_SUCCESS && gen)
                gpu.pcie_gen_max = static_cast<int>(gen);
        }
        if (n.DeviceGetMaxPcieLinkWidth) {
            unsigned int w = 0;
            if (n.DeviceGetMaxPcieLinkWidth(dev, &w) == nvml::NVML_SUCCESS && w)
                gpu.pcie_width_max = static_cast<int>(w);
        }
        return true;
    }
    return false;
}

// --- Backend classification ------------------------------------------------

enum class GpuBackend { Unknown, AMD, Intel, NVIDIA, Virtual };

constexpr unsigned int kVendorIntel = 0x8086;
constexpr unsigned int kVendorNvidia = 0x10de;
constexpr unsigned int kVendorAmd = 0x1002;
constexpr unsigned int kVendorVirtio = 0x1af4;
constexpr unsigned int kVendorVmware = 0x15ad;
constexpr unsigned int kVendorMicrosoft = 0x1414;
constexpr unsigned int kVendorQemu = 0x1b36;

GpuBackend backend_for_vendor(unsigned int vendor, unsigned int device) {
    (void)device;
    switch (vendor) {
        case kVendorIntel: return GpuBackend::Intel;
        case kVendorNvidia: return GpuBackend::NVIDIA;
        case kVendorAmd: return GpuBackend::AMD;
        case kVendorVirtio:
        case kVendorVmware:
        case kVendorMicrosoft:
        case kVendorQemu: return GpuBackend::Virtual;
        default: return GpuBackend::Unknown;
    }
}

std::string backend_name(GpuBackend b) {
    switch (b) {
        case GpuBackend::AMD: return "amd";
        case GpuBackend::Intel: return "intel";
        case GpuBackend::NVIDIA: return "nvidia";
        case GpuBackend::Virtual: return "virtual";
        case GpuBackend::Unknown: break;
    }
    return "unknown";
}

// Builds a human-readable model name from the vendor/device IDs and the PCI ID
// database.  Falls back to lspci, then to a synthesised identifier.
std::string resolve_model_name(const Config& cfg, const PciDevice& pci, const std::string& fallback_vendor) {
    // Resolve against the configured PCI ID databases (so fixture trees and
    // non-default roots are honoured).  Only fall back to the host database
    // when no paths were configured at all.
    PciIdDb local = load_pci_ids(cfg);
    if (auto n = local.device_name(pci.vendor, pci.device)) return *n;
    if (cfg.pci_ids_paths.empty()) {
        if (auto n = pci_ids().device_name(pci.vendor, pci.device)) return *n;
    }
    if (auto n = lspci_model(cfg, pci.slot)) return *n;
    std::ostringstream os;
    os << (fallback_vendor.empty() ? "PCI" : fallback_vendor) << " " << std::hex << pci.vendor << ":"
       << pci.device;
    return os.str();
}

// Intel i915 / xe sysfs data.
void read_intel_gpu(const Config& cfg, const DrmCard& card, GpuInfo& gpu) {
    const std::string dev = card.device_path;
    const std::string carddir = card.card_path;

    // Core/graphics frequency: i915 exposes gt_cur_freq_mhz and the per-GT
    // rps_cur_freq_mhz; xe uses freq0/... under cardN/device/tileN/gtN.
    if (auto v = read_ll(join_path(carddir, "gt_cur_freq_mhz"))) gpu.core_clock_mhz = static_cast<int>(*v);
    if (gpu.core_clock_mhz == 0) {
        if (auto v = read_ll(join_path(carddir, "gt/gt0/rps_cur_freq_mhz"))) gpu.core_clock_mhz = static_cast<int>(*v);
    }
    if (gpu.core_clock_mhz == 0) {
        for (const auto& entry : list_dir(join_path(carddir, "gt"))) {
            if (auto v = read_ll(join_path(join_path(carddir, "gt"), entry + "/rps_cur_freq_mhz"))) {
                gpu.core_clock_mhz = static_cast<int>(*v);
                break;
            }
        }
    }
    if (gpu.core_clock_mhz == 0) {
        // xe: /sys/class/drm/cardN/device/tile0/gt0/freq0/cur_freq (MHz)
        for (const auto& tile : list_dir(join_path(dev, "tile"))) {
            for (const auto& gt : list_dir(join_path(join_path(dev, "tile"), tile + "/gt"))) {
                for (const auto& fq : list_dir(join_path(join_path(join_path(dev, "tile"), tile + "/gt"), gt + "/freq"))) {
                    if (auto v = read_ll(join_path(join_path(join_path(join_path(dev, "tile"), tile + "/gt"), gt + "/freq"), fq + "/cur_freq"))) {
                        gpu.core_clock_mhz = static_cast<int>(*v);
                        break;
                    }
                }
                if (gpu.core_clock_mhz) break;
            }
            if (gpu.core_clock_mhz) break;
        }
    }
    if (auto v = read_ll(join_path(carddir, "gt_max_freq_mhz"))) gpu.core_clock_max_mhz = static_cast<int>(*v);

    // Memory (system-shared) clock is not exposed by the i915 sysfs interface.
    if (auto v = read_ll(join_path(carddir, "gt_RP0_freq_mhz"))) gpu.core_clock_max_mhz = static_cast<int>(*v);

    // Temperatures: GPU hwmon when present, otherwise the package/coretemp
    // sensors, which is all an integrated GPU exposes.
    auto hwmons = enumerate_hwmon(dev);
    for (const auto& h : hwmons) {
        auto temps = read_temperatures(h.path);
        if (!temps.empty()) {
            gpu.temperatures = temps;
            gpu.temperature_celsius = temps.front().celsius;
            break;
        }
    }
    if (gpu.temperatures.empty()) {
        // Fall back to the "coretemp"/"soc_dts" style sensors in the system.
        const std::string sys_hwmon = join_path(cfg.sys_root, "class/hwmon");
        for (const auto& name : list_dir(sys_hwmon)) {
            std::string p = join_path(sys_hwmon, name);
            std::string n = read_text(join_path(p, "name")).value_or("");
            if (n == "coretemp" || n == "k10temp" || n == "zenpower" || starts_with(n, "soc_dts")) {
                auto temps = read_temperatures(p);
                if (!temps.empty()) {
                    gpu.temperatures = temps;
                    gpu.temperature_celsius = temps.front().celsius;
                    break;
                }
            }
        }
    }

    // Fan: integrated GPUs have none; hwmon may still report the platform fan.
    for (const auto& h : hwmons) {
        if (auto rpm = read_fan_rpm(h.path)) {
            gpu.fan_rpm = *rpm;
            break;
        }
    }

    // Busy percentage: i915 PMU (events include rcs0-busy etc.) is only
    // reachable through perf_event_open and is disabled by default under
    // paranoid settings; try intel_gpu_top as the documented fallback.
    if (auto busy = intel_gpu_top_busy(cfg)) {
        gpu.utilization_percent = *busy;
    }
}

void read_amd_gpu(const DrmCard& card, GpuInfo& gpu) {
    const std::string dev = card.device_path;
    const std::string carddir = card.card_path;

    // amdgpu exposes gpu_busy_percent and mem_busy_percent at the card's top
    // level and/or under device/.
    for (const std::string& base : {carddir, dev}) {
        if (auto v = read_ll(join_path(base, "gpu_busy_percent"))) gpu.utilization_percent = static_cast<double>(*v);
        if (auto v = read_ll(join_path(base, "mem_busy_percent"))) gpu.memory_utilization_percent = static_cast<double>(*v);
    }

    // hwmon gives the GPU's own temperatures, fan and power.
    for (const auto& h : enumerate_hwmon(dev)) {
        auto temps = read_temperatures(h.path);
        if (!temps.empty()) {
            gpu.temperatures = temps;
            gpu.temperature_celsius = temps.front().celsius;
        }
        if (auto rpm = read_fan_rpm(h.path)) gpu.fan_rpm = *rpm;
        for (const auto& f : list_dir(h.path)) {
            if (f == "power1_average" || f == "power1_input") {
                if (auto v = read_ll(join_path(h.path, f))) { gpu.power_watts = static_cast<double>(*v) / 1e6; break; }
            }
        }
    }

    // Clocks: amdgpu exposes pp_dpm_* tables and (on newer kernels) explicit
    // *_clock files under device/.
    auto clock_from_pp = [&](const std::string& table) -> std::optional<int> {
        auto txt = read_text(join_path(dev, table));
        if (!txt) return std::nullopt;
        // "0: 500Mhz *\n1: 2500Mhz" — the active entry is starred.
        std::stringstream ss(*txt);
        std::string line;
        while (std::getline(ss, line)) {
            if (line.find('*') == std::string::npos) continue;
            auto pos = line.find("Mhz");
            if (pos == std::string::npos) pos = line.find("MHz");
            if (pos == std::string::npos) continue;
            size_t start = pos;
            while (start > 0 && (std::isdigit(static_cast<unsigned char>(line[start - 1])) || line[start - 1] == '.')) --start;
            if (auto v = parse_double(line.substr(start, pos - start))) return static_cast<int>(std::lround(*v));
        }
        return std::nullopt;
    };
    if (auto v = clock_from_pp("pp_dpm_sclk")) gpu.core_clock_mhz = *v;
    if (auto v = clock_from_pp("pp_dpm_mclk")) gpu.memory_clock_mhz = *v;

    // VRAM usage: amdgpu_expose_usage_info exposes mem_info_* when enabled;
    // the total is always available from the BAR0 resource size.
    if (auto v = read_ll(join_path(dev, "mem_info_vram_total"))) gpu.vram_total_bytes = static_cast<uint64_t>(*v);
    if (auto v = read_ll(join_path(dev, "mem_info_vram_used"))) gpu.vram_used_bytes = static_cast<uint64_t>(*v);
    if (auto v = read_ll(join_path(dev, "mem_info_gtt_total"))) gpu.gtt_total_bytes = static_cast<uint64_t>(*v);
    if (auto v = read_ll(join_path(dev, "mem_info_gtt_used"))) gpu.gtt_used_bytes = static_cast<uint64_t>(*v);

    // Card-level name from the file backing the "product_name" / "name".
    if (auto v = read_text(join_path(dev, "product_name"))) gpu.model_name = *v;
}

void read_nvidia_gpu(const Config& cfg, const DrmCard& card, GpuInfo& gpu) {
    const std::string dev = card.device_path;

    // nvidia-smi / NVML is the only reliable telemetry source; the kernel
    // driver exposes almost nothing through sysfs.
    const auto& n = nvml::nvml_instance(cfg.nvidia_ml_lib);
    if (n.ok()) fill_from_nvml(n, gpu);

    // The proprietary driver does publish a small hwmon device in newer
    // releases; use it for anything NVML did not fill.
    for (const auto& h : enumerate_hwmon(dev)) {
        if (gpu.temperatures.empty()) {
            auto temps = read_temperatures(h.path);
            if (!temps.empty()) {
                gpu.temperatures = temps;
                gpu.temperature_celsius = temps.front().celsius;
            }
        }
        if (!gpu.fan_rpm) { if (auto rpm = read_fan_rpm(h.path)) gpu.fan_rpm = *rpm; }
    }
    (void)cfg;
}

} // namespace

// ---------------------------------------------------------------------------
// Snapshot assembly
// ---------------------------------------------------------------------------

GpuInfo make_gpu_from_card(const Config& cfg, const DrmCard& card, const std::vector<PciDevice>& pci_devices) {
    GpuInfo g;
    const std::string dev = card.device_path;

    // PCI identity comes from sysfs attributes on the device directory.
    unsigned int vendor = 0, device = 0;
    if (auto v = read_text(join_path(dev, "vendor"))) if (auto h = parse_hex_id(*v)) vendor = *h;
    if (auto v = read_text(join_path(dev, "device"))) if (auto h = parse_hex_id(*v)) device = *h;

    g.pci_vendor_id = vendor;
    g.pci_device_id = device;
    g.pci_slot = basename_of(dev);
    // The "device" directory is usually a symlink into /sys/devices/.../0000:00:02.0.
    if (auto real = read_symlink_abs(join_path(card.card_path, "device"))) {
        g.pci_slot = basename_of(*real);
    }
    // Prefer the PCI device's own slot id from the bus enumeration when we have it.
    for (const auto& p : pci_devices) {
        if (p.vendor == vendor && p.device == device) {
            g.pci_slot = p.slot;
            break;
        }
    }

    g.driver = card.driver;
    g.backend = backend_name(backend_for_vendor(vendor, device));
    g.vendor = backend_name(backend_for_vendor(vendor, device));
    if (g.vendor == "unknown" || g.vendor == "virtual") {
        PciIdDb local = load_pci_ids(cfg);
        if (auto n = local.vendor_name(vendor)) g.vendor = *n;
        else if (cfg.pci_ids_paths.empty()) {
            if (auto host = pci_ids().vendor_name(vendor)) g.vendor = *host;
        }
    }

    g.model_name = resolve_model_name(cfg, PciDevice{g.pci_slot, dev, vendor, device, 0, 0, 0, -1, card.driver},
                                      g.vendor);

    // PCIe link info, from the PCI device directory.
    PcieLink link = read_pcie_link(dev);
    g.pcie_gen_current = link.gen_current;
    g.pcie_gen_max = link.gen_max;
    g.pcie_width_current = link.width_current;
    g.pcie_width_max = link.width_max;
    g.link_speed_string = link.speed_string;
    g.max_link_speed_string = link.max_speed_string;

    // Prefer the hwmon device that actually belongs to the GPU (some drivers
    // expose more than one; pick the first with a temperature channel).
    std::string first_any;
    for (const auto& h : enumerate_hwmon(dev)) {
        if (first_any.empty()) first_any = h.path;
        if (!read_temperatures(h.path).empty()) {
            g.hwmon_path = h.path;
            break;
        }
    }
    if (g.hwmon_path.empty()) g.hwmon_path = first_any;

    if (g.backend == "amd") read_amd_gpu(card, g);
    else if (g.backend == "intel") read_intel_gpu(cfg, card, g);
    else if (g.backend == "nvidia") read_nvidia_gpu(cfg, card, g);

    g.available = true;
    return g;
}

GpuInfo make_gpu_from_pci_only(const Config& cfg, const PciDevice& pci) {
    GpuInfo g;
    g.pci_vendor_id = pci.vendor;
    g.pci_device_id = pci.device;
    g.pci_slot = pci.slot;
    g.driver = pci.driver;
    g.backend = backend_name(backend_for_vendor(pci.vendor, pci.device));
    g.vendor = g.backend;
    if (g.vendor == "unknown" || g.vendor == "virtual") {
        PciIdDb local = load_pci_ids(cfg);
        if (auto n = local.vendor_name(pci.vendor)) g.vendor = *n;
        else if (cfg.pci_ids_paths.empty()) {
            if (auto host = pci_ids().vendor_name(pci.vendor)) g.vendor = *host;
        }
    }
    g.model_name = resolve_model_name(cfg, pci, g.vendor);

    PcieLink link = read_pcie_link(pci.sysfs_dir);
    g.pcie_gen_current = link.gen_current;
    g.pcie_gen_max = link.gen_max;
    g.pcie_width_current = link.width_current;
    g.pcie_width_max = link.width_max;
    g.link_speed_string = link.speed_string;
    g.max_link_speed_string = link.max_speed_string;

    for (const auto& h : enumerate_hwmon(pci.sysfs_dir)) {
        if (g.hwmon_path.empty()) g.hwmon_path = h.path;
        if (!read_temperatures(h.path).empty()) { g.hwmon_path = h.path; break; }
    }
    // GPU-side telemetry for the vendor sysfs that does not require DRM.
    if (g.backend == "amd") {
        const std::string& dev = pci.sysfs_dir;
        if (auto v = read_ll(join_path(dev, "gpu_busy_percent"))) g.utilization_percent = static_cast<double>(*v);
        if (auto v = read_ll(join_path(dev, "mem_busy_percent"))) g.memory_utilization_percent = static_cast<double>(*v);
        if (auto v = read_ll(join_path(dev, "mem_info_vram_total"))) g.vram_total_bytes = static_cast<uint64_t>(*v);
        if (auto v = read_ll(join_path(dev, "mem_info_vram_used"))) g.vram_used_bytes = static_cast<uint64_t>(*v);
        if (auto v = read_ll(join_path(dev, "mem_info_gtt_total"))) g.gtt_total_bytes = static_cast<uint64_t>(*v);
        if (auto v = read_ll(join_path(dev, "mem_info_gtt_used"))) g.gtt_used_bytes = static_cast<uint64_t>(*v);
        for (const auto& h : enumerate_hwmon(dev)) {
            auto temps = read_temperatures(h.path);
            if (!temps.empty()) { g.temperatures = temps; g.temperature_celsius = temps.front().celsius; }
            if (auto rpm = read_fan_rpm(h.path)) g.fan_rpm = *rpm;
        }
    } else if (g.backend == "nvidia") {
        const auto& n = nvml::nvml_instance(cfg.nvidia_ml_lib);
        if (n.ok()) fill_from_nvml(n, g);
    }

    g.available = true;
    return g;
}

// ---------------------------------------------------------------------------
// Snapshot
// ---------------------------------------------------------------------------

Snapshot Snapshot::collect(const Config& cfg) {
    Snapshot s;
    s.timestamp_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    s.monotonic_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());

    // --- CPU ---------------------------------------------------------------
    read_cpuinfo(cfg, s.cpu);
    read_cpu_cache(cfg, s.cpu);
    read_cpu_sysfs(cfg, s.cpu);
    read_cpu_stat(cfg, s.cpu);

    // --- GPU ---------------------------------------------------------------
    auto cards = enumerate_drm_cards(cfg);
    auto pci = enumerate_pci(cfg);

    std::vector<GpuInfo> gpus;
    for (const auto& card : cards) {
        gpus.push_back(make_gpu_from_card(cfg, card, pci));
    }
    // Any display-class PCI device without a DRM card still has a model name,
    // PCIe link info and possibly NVML telemetry.
    for (const auto& p : pci) {
        if (!is_display_class(p.pci_class)) continue;
        bool covered = false;
        for (const auto& g : gpus) {
            if (g.pci_slot == p.slot) { covered = true; break; }
        }
        if (covered) continue;
        gpus.push_back(make_gpu_from_pci_only(cfg, p));
    }
    s.gpus = std::move(gpus);
    return s;
}

// ---------------------------------------------------------------------------
// UtilizationTracker
// ---------------------------------------------------------------------------

void UtilizationTracker::reset() {
    m_prev.reset();
    m_tree_prev.reset();
    m_tree_total_prev = CpuTimes{};
}

UsageSample UtilizationTracker::update(const Snapshot& snap) {
    UsageSample out;
    out.valid = true;
    if (!m_prev || m_prev->total <= snap.cpu.total_times.total) {
        if (m_prev) out = make_usage(*m_prev, snap.cpu.total_times, true);
        m_prev = snap.cpu.total_times;
        return out;
    }
    out = make_usage(*m_prev, snap.cpu.total_times, true);
    m_prev = snap.cpu.total_times;
    return out;
}

CpuUsageTree UtilizationTracker::update_tree(const CpuCollection& now) {
    CpuUsageTree tree;
    tree.valid = true;

    auto find_prev_times = [this](int idx) -> const CpuTimes* {
        if (!m_tree_prev) return nullptr;
        for (const auto& c : *m_tree_prev) {
            if (c.index == idx) return &c.times;
        }
        return nullptr;
    };

    bool have_prev = static_cast<bool>(m_tree_prev);
    if (have_prev) {
        tree.total = make_usage(m_tree_total_prev, now.total_times, true);
        for (const auto& c : now.cpus) {
            UsageSample u;
            if (const CpuTimes* p = find_prev_times(c.index)) u = make_usage(*p, c.times, true);
            tree.per_cpu.emplace_back(u);
        }
    } else {
        tree.total.valid = true;
        tree.per_cpu.assign(now.cpus.size(), UsageSample{});
    }

    m_tree_prev = now.cpus;
    m_tree_total_prev = now.total_times;
    return tree;
}

// Recomputes the per-CPU usage relative to the *previous* snapshot rather than
// storing an absolute counter dump.  Kept separate so the tracker stays
// cheap to copy.
void UtilizationTracker::prime(const CpuCollection& now) {
    m_tree_prev = now.cpus;
    m_tree_total_prev = now.total_times;
}

// ---------------------------------------------------------------------------
// JSON serialisation
// ---------------------------------------------------------------------------

namespace {

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

std::string json_str(const std::string& s) { return "\"" + json_escape(s) + "\""; }

std::string json_num(double v, int precision = 2) {
    if (!std::isfinite(v)) return "null";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", precision, v);
    return std::string(buf);
}

std::string json_int(long long v) { return std::to_string(v); }

void emit_cache(std::ostream& os, const CacheInfo& c, const std::string& indent) {
    os << indent << "{";
    os << "\"level\":" << c.level;
    os << ",\"type\":" << json_str(c.type);
    os << ",\"size_bytes\":" << (c.size_bytes ? json_int(static_cast<long long>(*c.size_bytes)) : std::string("null"));
    os << ",\"shared_cpu_list\":" << json_str(c.shared_cpu_list);
    os << ",\"ways_of_associativity\":" << (c.ways_of_associativity ? json_int(*c.ways_of_associativity) : std::string("null"));
    os << ",\"number_of_sets\":" << (c.number_of_sets ? json_int(*c.number_of_sets) : std::string("null"));
    os << ",\"coherency_line_size\":" << (c.coherency_line_size ? json_int(*c.coherency_line_size) : std::string("null"));
    os << "}";
}

void emit_cpu(std::ostream& os, const CpuInfo& c, const std::string& indent) {
    os << indent << "{";
    os << "\"index\":" << c.index;
    os << ",\"model_name\":" << json_str(c.model_name);
    os << ",\"vendor_id\":" << json_str(c.vendor_id);
    os << ",\"family\":" << json_int(c.family);
    os << ",\"model\":" << json_int(c.model);
    os << ",\"stepping\":" << json_int(c.stepping);
    os << ",\"microcode\":" << json_str(c.microcode);
    os << ",\"physical_id\":" << json_int(c.physical_id);
    os << ",\"core_id\":" << json_int(c.core_id);
    os << ",\"freq_khz\":" << (c.freq_khz ? json_int(*c.freq_khz) : std::string("null"));
    os << ",\"freq_min_khz\":" << (c.freq_min_khz ? json_int(*c.freq_min_khz) : std::string("null"));
    os << ",\"freq_max_khz\":" << (c.freq_max_khz ? json_int(*c.freq_max_khz) : std::string("null"));
    os << ",\"freq_base_khz\":" << (c.freq_base_khz ? json_int(*c.freq_base_khz) : std::string("null"));
    os << ",\"governor\":" << json_str(c.governor);
    os << ",\"scaling_driver\":" << json_str(c.scaling_driver);
    os << ",\"thread_siblings\":[";
    for (size_t i = 0; i < c.thread_siblings.size(); ++i) {
        if (i) os << ",";
        os << c.thread_siblings[i];
    }
    os << "]";
    os << ",\"times\":{";
    os << "\"user\":" << c.times.user << ",\"nice\":" << c.times.nice << ",\"system\":" << c.times.system
       << ",\"idle\":" << c.times.idle << ",\"iowait\":" << c.times.iowait << ",\"irq\":" << c.times.irq
       << ",\"softirq\":" << c.times.softirq << ",\"steal\":" << c.times.steal << ",\"total\":" << c.times.total << "}";
    os << "}";
}

void emit_gpu(std::ostream& os, const GpuInfo& g, const std::string& indent) {
    os << indent << "{";
    os << "\"pci_slot\":" << json_str(g.pci_slot);
    os << ",\"pci_vendor_id\":" << g.pci_vendor_id;
    os << ",\"pci_device_id\":" << g.pci_device_id;
    os << ",\"model_name\":" << json_str(g.model_name);
    os << ",\"vendor\":" << json_str(g.vendor);
    os << ",\"driver\":" << json_str(g.driver);
    os << ",\"backend\":" << json_str(g.backend);
    os << ",\"pcie_gen_current\":" << g.pcie_gen_current;
    os << ",\"pcie_gen_max\":" << g.pcie_gen_max;
    os << ",\"pcie_width_current\":" << g.pcie_width_current;
    os << ",\"pcie_width_max\":" << g.pcie_width_max;
    os << ",\"link_speed\":" << json_str(g.link_speed_string);
    os << ",\"max_link_speed\":" << json_str(g.max_link_speed_string);
    os << ",\"utilization_percent\":" << json_num(g.utilization_percent, 1);
    os << ",\"memory_utilization_percent\":" << json_num(g.memory_utilization_percent, 1);
    os << ",\"core_clock_mhz\":" << g.core_clock_mhz;
    os << ",\"core_clock_max_mhz\":" << g.core_clock_max_mhz;
    os << ",\"memory_clock_mhz\":" << g.memory_clock_mhz;
    os << ",\"vram_total_bytes\":" << g.vram_total_bytes;
    os << ",\"vram_used_bytes\":" << g.vram_used_bytes;
    os << ",\"vram_free_bytes\":" << g.vram_free_bytes;
    os << ",\"gtt_total_bytes\":" << g.gtt_total_bytes;
    os << ",\"gtt_used_bytes\":" << g.gtt_used_bytes;
    os << ",\"temperature_celsius\":";
    if (g.temperature_celsius) os << json_num(*g.temperature_celsius, 1);
    else os << "null";
    os << ",\"fan_rpm\":" << g.fan_rpm;
    os << ",\"fan_percent\":" << g.fan_percent;
    os << ",\"power_watts\":" << json_num(g.power_watts, 2);
    os << ",\"temperatures\":[";
    for (size_t i = 0; i < g.temperatures.size(); ++i) {
        if (i) os << ",";
        os << "{\"label\":" << json_str(g.temperatures[i].label)
           << ",\"index\":" << g.temperatures[i].index
           << ",\"celsius\":" << json_num(g.temperatures[i].celsius, 1) << "}";
    }
    os << "]";
    os << "}";
}

} // namespace

std::string to_json(const CpuCollection& cpu) {
    std::ostringstream os;
    os << "{";
    os << "\"model_name\":" << json_str(cpu.model_name);
    os << ",\"vendor_id\":" << json_str(cpu.vendor_id);
    os << ",\"family\":" << json_int(cpu.family);
    os << ",\"model\":" << json_int(cpu.model);
    os << ",\"stepping\":" << json_int(cpu.stepping);
    os << ",\"microcode\":" << json_str(cpu.microcode);
    os << ",\"logical_count\":" << cpu.logical_count;
    os << ",\"physical_cores\":" << cpu.physical_cores;
    os << ",\"package_count\":" << cpu.package_count;
    os << ",\"smt_enabled\":" << (cpu.smt_enabled ? "true" : "false");
    os << ",\"online_cpus\":[";
    for (size_t i = 0; i < cpu.online_cpus.size(); ++i) { if (i) os << ","; os << cpu.online_cpus[i]; }
    os << "]";
    os << ",\"caches\":[";
    for (size_t i = 0; i < cpu.caches.size(); ++i) {
        if (i) os << ",";
        os << "\n    ";
        emit_cache(os, cpu.caches[i], "");
    }
    os << "\n  ]";
    os << ",\"cpus\":[";
    for (size_t i = 0; i < cpu.cpus.size(); ++i) {
        if (i) os << ",";
        os << "\n    ";
        emit_cpu(os, cpu.cpus[i], "");
    }
    os << "\n  ]";
    os << "}";
    return os.str();
}

std::string to_json(const GpuInfo& gpu) {
    std::ostringstream os;
    emit_gpu(os, gpu, "");
    return os.str();
}

std::string to_json(const Snapshot& snap) {
    std::ostringstream os;
    os << "{";
    os << "\"timestamp_ns\":" << snap.timestamp_ns;
    os << ",\"monotonic_ns\":" << snap.monotonic_ns;
    os << ",\"cpu\":" << to_json(snap.cpu);
    os << ",\"gpus\":[";
    for (size_t i = 0; i < snap.gpus.size(); ++i) {
        if (i) os << ",";
        os << "\n    " << to_json(snap.gpus[i]);
    }
    os << "\n  ]";
    os << "}";
    return os.str();
}

std::string to_json(const UsageSample& u) {
    std::ostringstream os;
    os << "{\"valid\":" << (u.valid ? "true" : "false")
       << ",\"usage_percent\":" << json_num(u.usage_percent, 2)
       << ",\"user_percent\":" << json_num(u.user_percent, 2)
       << ",\"system_percent\":" << json_num(u.system_percent, 2)
       << ",\"iowait_percent\":" << json_num(u.iowait_percent, 2)
       << ",\"irq_percent\":" << json_num(u.irq_percent, 2)
       << ",\"softirq_percent\":" << json_num(u.softirq_percent, 2)
       << ",\"steal_percent\":" << json_num(u.steal_percent, 2)
       << ",\"idle_percent\":" << json_num(u.idle_percent, 2)
       << ",\"total_delta\":" << u.total_delta << "}";
    return os.str();
}

std::string to_json(const CpuUsageTree& tree) {
    std::ostringstream os;
    os << "{\"valid\":" << (tree.valid ? "true" : "false") << ",\"total\":" << to_json(tree.total) << ",\"per_cpu\":[";
    for (size_t i = 0; i < tree.per_cpu.size(); ++i) {
        if (i) os << ",";
        os << to_json(tree.per_cpu[i]);
    }
    os << "]}";
    return os.str();
}

// ---------------------------------------------------------------------------
// Convenience
// ---------------------------------------------------------------------------

std::string to_human_summary(const GpuInfo& g) {
    std::ostringstream os;
    os << g.model_name << " [" << g.vendor << "/" << g.driver << "]";
    os << " pcie gen" << g.pcie_gen_current << " x" << g.pcie_width_current;
    if (g.utilization_percent > 0) os << " util " << format_double(g.utilization_percent, 1) << "%";
    if (g.core_clock_mhz) os << " core " << g.core_clock_mhz << "MHz";
    if (g.memory_clock_mhz) os << " mem " << g.memory_clock_mhz << "MHz";
    if (g.vram_total_bytes) os << " vram " << (g.vram_total_bytes / (1024 * 1024)) << "MiB";
    if (g.temperature_celsius) os << " " << format_double(*g.temperature_celsius, 1) << "C";
    return os.str();
}

} // namespace gpu_cpu
