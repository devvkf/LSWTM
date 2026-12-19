// proc_net.cpp — Linux /proc + /sys collector (processes, memory, disks, network).
//
// Self-contained, single translation unit. Build:
//   g++ -std=c++20 -O2 -pthread -o proc_net proc_net.cpp                          # CLI
//   g++ -std=c++20 -O2 -pthread -DPROC_NET_NO_MAIN -DPROC_NET_TESTS
//       -o proc_net_tests proc_net.cpp && ./proc_net_tests                         # unit tests
//   g++ -std=c++20 -O2 -pthread -DPROC_NET_NO_MAIN -c proc_net.cpp -o proc_net.o  # library object
// Tests live in proc_net_tests.cpp and are #included by this file when
// PROC_NET_TESTS is defined.
//
// Design notes
//  * Every collector takes a `Roots` struct (proc root, sys root, lsblk binary),
//    so the whole thing is testable against synthetic /proc and /sys trees.
//  * Pure parsers are free functions operating on strings, exposed in namespace
//    procnet so tests can call them directly.
//  * Sampling is done by `Collector`, which keeps the previous snapshot so
//    deltas (CPU time, disk bytes, net bytes) become rates.
//  * Signals are sent with the raw kill(2) syscall targeting exactly one PID
//    (never a process group). Critical PIDs (init, kthreadd, the caller, its
//    parent, kernel threads, and name-matched system processes) are refused
//    before any syscall is made.
//
// The header part below is usable as a library interface. Everything in
// namespace procnet is a declaration; definitions live further down in the
// same file.

#ifndef PROC_NET_CPP
#define PROC_NET_CPP

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace procnet {

// ---------------------------------------------------------------------------
// Filesystem roots (overridable for tests)
// ---------------------------------------------------------------------------
struct Roots {
    std::string proc = "/proc";
    std::string sys = "/sys";
    std::string lsblk = "lsblk"; // binary used for device model names; "" disables
};

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------
using u64 = std::uint64_t;
using i64 = std::int64_t;

std::optional<std::string> read_file(const std::string& path);
std::optional<std::string> read_trimmed(const std::string& path);
std::optional<std::vector<std::string>> list_dir(const std::string& path);
std::vector<std::string> split_ws(std::string_view s);
std::vector<std::string> split_char(std::string_view s, char sep);
std::string first_token(std::string_view s);
std::optional<u64> parse_u64(std::string_view s);
std::optional<i64> parse_i64(std::string_view s);
std::optional<double> parse_double(std::string_view s);
std::string trim(std::string_view s);
std::string format_double(double v, int prec = 2);

// ---------------------------------------------------------------------------
// Process model
// ---------------------------------------------------------------------------
struct ProcessInfo {
    int pid = 0;
    int ppid = 0;
    std::string name;      // comm (from stat, parens stripped)
    std::string cmdline;   // NUL-separated argv joined with spaces
    char state = '?';
    int threads = 0;
    int priority = 0;      // stat field 18 (raw kernel priority)
    int nice = 0;          // stat field 19 (-20..19)
    int last_cpu = -1;     // stat field 39
    int rt_priority = 0;   // stat field 40
    u64 utime = 0;         // ticks (field 14)
    u64 stime = 0;         // ticks (field 15)
    u64 starttime = 0;     // ticks since boot (field 22)
    u64 cutime = 0, cstime = 0; // waited-for children (fields 16,17)

    u64 rss_pages = 0;     // stat field 24
    u64 vsize = 0;         // stat field 23 (bytes)
    u64 vm_rss_kb = 0;     // from status
    u64 vm_hwm_kb = 0;
    u64 vm_swap_kb = 0;
    u64 pss_kb = 0;        // from smaps_rollup (0 if unreadable)
    u64 pss_anon_kb = 0;
    u64 pss_file_kb = 0;

    u64 read_bytes = 0;    // /proc/pid/io
    u64 write_bytes = 0;
    u64 cancelled_write_bytes = 0;
    bool io_available = false;

    int fd_count = 0;      // number of entries in /proc/pid/fd
    bool fd_available = false;

    uid_t uid = 0;
    gid_t gid = 0;

    // Derived on demand by Collector (rates); zero in a single snapshot.
    double cpu_percent = 0.0;      // relative to one core (can exceed 100)
    double cpu_percent_total = 0.0; // relative to all cores (0..100)
    double disk_read_bps = 0.0;
    double disk_write_bps = 0.0;

    // Thread IDs from /proc/<pid>/task (may be empty if unreadable).
    std::vector<int> thread_ids;
    bool threads_available = false;

    u64 total_cpu_ticks() const { return utime + stime; }
};

struct SystemCpu {
    u64 user = 0, nice = 0, system = 0, idle = 0, iowait = 0;
    u64 irq = 0, softirq = 0, steal = 0, guest = 0, guest_nice = 0;
    u64 total() const {
        return user + nice + system + idle + iowait + irq + softirq + steal;
    }
    u64 busy() const {
        // guest is included in user already on Linux; don't double count.
        return total() - idle - iowait;
    }
};

// ---------------------------------------------------------------------------
// Memory model
// ---------------------------------------------------------------------------
struct MemoryInfo {
    u64 mem_total_kb = 0;
    u64 mem_free_kb = 0;
    u64 mem_available_kb = 0;
    u64 buffers_kb = 0;
    u64 cached_kb = 0;      // "Cached" only (includes tmpfs/shmem)
    u64 sreclaimable_kb = 0;
    u64 shmem_kb = 0;
    u64 anon_pages_kb = 0;
    u64 dirty_kb = 0;
    u64 writeback_kb = 0;
    u64 slab_kb = 0;
    u64 page_tables_kb = 0;
    u64 kernel_stack_kb = 0;
    u64 vmalloc_used_kb = 0;
    u64 committed_as_kb = 0;
    u64 commit_limit_kb = 0;

    // Swap
    u64 swap_total_kb = 0;
    u64 swap_free_kb = 0;
    u64 swap_cached_kb = 0;
    u64 zswap_kb = 0;
    u64 zswapped_kb = 0;

    // Hugepages (explicit + transparent)
    u64 hugepages_total = 0;
    u64 hugepages_free = 0;
    u64 hugepages_rsvd = 0;
    u64 hugepages_surp = 0;
    u64 hugepagesize_kb = 0;
    u64 hugetlb_kb = 0;
    u64 anon_hugepages_kb = 0;
    u64 shmem_hugepages_kb = 0;
    u64 file_hugepages_kb = 0;

    // zram block devices
    struct Zram {
        std::string name;
        u64 disksize = 0;     // bytes
        u64 orig_data_size = 0;
        u64 compr_data_size = 0;
        u64 mem_used_total = 0;
        u64 num_reads = 0, num_writes = 0;
    };
    std::vector<Zram> zram;

    // Derived helpers
    u64 swap_used_kb() const { return swap_total_kb > swap_free_kb ? swap_total_kb - swap_free_kb : 0; }
    u64 used_kb() const { return mem_total_kb > mem_available_kb ? mem_total_kb - mem_available_kb : 0; }
    // "real" cache: page cache minus shmem, plus reclaimable slab and buffers
    u64 cache_kb() const {
        const u64 page_cache = cached_kb > shmem_kb ? cached_kb - shmem_kb : 0;
        return page_cache + sreclaimable_kb + buffers_kb;
    }
    double used_percent() const {
        return mem_total_kb ? 100.0 * static_cast<double>(used_kb()) / static_cast<double>(mem_total_kb) : 0.0;
    }
    double swap_percent() const {
        return swap_total_kb ? 100.0 * static_cast<double>(swap_used_kb()) / static_cast<double>(swap_total_kb) : 0.0;
    }
};

// ---------------------------------------------------------------------------
// Disk model
// ---------------------------------------------------------------------------
struct DiskInfo {
    std::string name;
    unsigned major = 0, minor = 0;
    bool is_partition = false;
    u64 reads_completed = 0, reads_merged = 0, sectors_read = 0, read_ms = 0;
    u64 writes_completed = 0, writes_merged = 0, sectors_written = 0, write_ms = 0;
    u64 in_flight = 0, io_ms = 0, weighted_io_ms = 0;
    u64 discards_completed = 0, discards_merged = 0, sectors_discarded = 0, discard_ms = 0;
    u64 flushes_completed = 0, flush_ms = 0;

    std::string model;      // from lsblk or sysfs
    std::string vendor;
    std::string serial;
    std::string transport;  // nvme/sata/usb/...
    bool rotational = false;
    u64 size_bytes = 0;
    bool removable = false;

    std::optional<double> temp_c;      // composite / main sensor
    std::optional<double> temp_max_c;  // highest sensor
    std::optional<double> temp_crit_c;
    std::string temp_label;

    // Rates (filled by Collector)
    double read_bytes_per_sec = 0.0;
    double write_bytes_per_sec = 0.0;
    double util_percent = 0.0;

    u64 read_bytes() const { return sectors_read * 512ULL; }
    u64 write_bytes() const { return sectors_written * 512ULL; }
};

// ---------------------------------------------------------------------------
// Network model
// ---------------------------------------------------------------------------
struct NetInterface {
    std::string name;
    u64 rx_bytes = 0, rx_packets = 0, rx_errs = 0, rx_drop = 0, rx_fifo = 0;
    u64 rx_frame = 0, rx_compressed = 0, rx_multicast = 0;
    u64 tx_bytes = 0, tx_packets = 0, tx_errs = 0, tx_drop = 0, tx_fifo = 0;
    u64 tx_colls = 0, tx_carrier = 0, tx_compressed = 0;

    bool is_loopback = false;
    bool is_wireless = false;
    bool is_virtual = false;  // no /sys/class/net/<if>/device
    std::string operstate;    // up/down/unknown
    std::string address;      // MAC
    int speed_mbps = -1;      // -1 unknown (lo / wireless often EINVAL)
    int duplex = -1;          // -1 unknown, 0 half, 1 full
    u64 mtu = 0;

    // Rates (filled by Collector)
    double rx_bytes_per_sec = 0.0;
    double tx_bytes_per_sec = 0.0;
    double rx_packets_per_sec = 0.0;
    double tx_packets_per_sec = 0.0;
    double link_util_percent = 0.0; // max(rx,tx) as % of link speed
};

// ---------------------------------------------------------------------------
// Pure parsers (unit-testable)
// ---------------------------------------------------------------------------
std::optional<ProcessInfo> parse_proc_stat(std::string_view content);
void parse_proc_status(std::string_view content, ProcessInfo& p);
void parse_proc_io(std::string_view content, ProcessInfo& p);
void parse_smaps_rollup(std::string_view content, ProcessInfo& p);
std::string parse_cmdline(std::string_view content);

SystemCpu parse_cpu_stat_line(std::string_view line);
std::optional<SystemCpu> parse_proc_stat_cpu(std::string_view content);

MemoryInfo parse_meminfo(std::string_view content);
void parse_swaps(std::string_view content, MemoryInfo& m);
void parse_zram_mm_stat(std::string_view content, MemoryInfo::Zram& z);

DiskInfo parse_diskstats_line(std::string_view line);
std::vector<DiskInfo> parse_diskstats(std::string_view content);

NetInterface parse_net_dev_line(std::string_view line);
std::vector<NetInterface> parse_net_dev(std::string_view content);

// lsblk -J parser: name -> model / vendor / transport / rotational / size
struct LsblkEntry {
    std::string name, model, vendor, tran, serial, type;
    std::optional<bool> rotational;
    std::optional<u64> size_bytes;
};
std::vector<LsblkEntry> parse_lsblk_json(std::string_view json);

// ---------------------------------------------------------------------------
// Collectors
// ---------------------------------------------------------------------------
std::optional<ProcessInfo> collect_process(int pid, const Roots& roots, bool with_pss = true,
                                           bool with_threads = false);
std::vector<ProcessInfo> collect_processes(const Roots& roots, bool with_pss = true);

// Block device bookkeeping derived from /proc/diskstats and /sys/block:
// which entries are whole disks (as opposed to partitions) and whether a
// partition belongs to a given disk (e.g. nvme0n1 -> nvme0n1p2).
bool is_whole_disk(const DiskInfo& d, const Roots& roots);
std::string disk_for_partition(const std::string& part, const std::vector<std::string>& disks);

SystemCpu collect_system_cpu(const Roots& roots);
MemoryInfo collect_memory(const Roots& roots);
std::vector<DiskInfo> collect_disks(const Roots& roots, bool use_lsblk = true);
std::vector<NetInterface> collect_net(const Roots& roots);

// ---------------------------------------------------------------------------
// Signal control with critical-PID protection
// ---------------------------------------------------------------------------
enum class SigAction { Ok, ProtectedPid, PermissionDenied, NoSuchProcess, InvalidSignal, Failed };

struct SignalResult {
    SigAction action = SigAction::Failed;
    int err = 0;
    std::string message;
    bool ok() const { return action == SigAction::Ok; }
};

struct ProtectionPolicy {
    std::set<int> protected_pids = {1, 2}; // init, kthreadd
    std::set<std::string> protected_names = {
        "systemd", "init", "kthreadd", "kernel", "kcompactd", "kswapd0", "watchdog",
        "migration", "rcu_sched", "rcu_preempt", "kworker", "kthreadd", "dbus-daemon",
        "Xorg", "Xwayland", "gnome-shell", "sshd", "lswtm"
    };
    bool protect_self = true;
    bool protect_parent = true;
    uid_t min_uid_protected = 0; // extra: refuse to kill PIDs owned by root unless owner
    bool allow_self = false;
    int min_nice = -20, max_nice = 19;
};

bool is_protected_pid(int pid, const ProtectionPolicy& policy);
// Checks name too (needs /proc); returns a human reason when protected.
std::optional<std::string> protection_reason(int pid, const Roots& roots, const ProtectionPolicy& policy);

SignalResult send_signal(int pid, int sig, const Roots& roots, const ProtectionPolicy& policy = {});
SignalResult terminate_process(int pid, const Roots& roots, const ProtectionPolicy& policy = {});
SignalResult kill_process(int pid, const Roots& roots, const ProtectionPolicy& policy = {});
SignalResult renice_process(int pid, int nice_value, const Roots& roots, const ProtectionPolicy& policy = {});

// ---------------------------------------------------------------------------
// Stateful collector: keeps previous snapshot and produces rates.
// ---------------------------------------------------------------------------
class Collector {
public:
    explicit Collector(Roots roots = {}) : roots_(std::move(roots)) {}

    struct Snapshot {
        std::chrono::steady_clock::time_point when;
        double interval_s = 0.0;
        SystemCpu cpu;
        double cpu_busy_percent = 0.0; // system-wide, 0..100
        double per_core_percent = 0.0; // informational (busy% per core avg)
        MemoryInfo mem;
        std::vector<ProcessInfo> processes;
        std::vector<DiskInfo> disks;
        std::vector<NetInterface> net;
        int ncpu = 1;
    };

    // Takes a fresh snapshot and computes deltas vs the previous one.
    Snapshot sample(bool with_pss = false);
    int cpu_count() const { return ncpu_; }

private:
    Roots roots_;
    int ncpu_ = 1;
    std::optional<Snapshot> prev_;
    std::unordered_map<int, std::pair<u64, u64>> prev_proc_;      // pid -> (cpu ticks, starttime)
    std::unordered_map<int, std::pair<u64, u64>> prev_proc_io_;   // pid -> (r, w)
    std::unordered_map<std::string, std::pair<u64, u64>> prev_disk_;
    std::unordered_map<std::string, std::pair<u64, u64>> prev_net_;
};

// ---------------------------------------------------------------------------
// Rendering helpers (text report for the CLI)
// ---------------------------------------------------------------------------
std::string render_report(const Collector::Snapshot& s, bool show_all = false);

} // namespace procnet

#endif // PROC_NET_CPP

// ===========================================================================
// Implementation
// ===========================================================================
#ifndef PROC_NET_NO_IMPL
#define PROC_NET_NO_IMPL

namespace procnet {

// ---------------------------------------------------------------------------
// Utilities
// ---------------------------------------------------------------------------
std::string trim(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r')) --e;
    return std::string(s.substr(b, e - b));
}

std::optional<std::string> read_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    std::string out;
    char buf[8192];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return std::nullopt;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > (16u << 20)) break; // sanity cap
    }
    ::close(fd);
    return out;
}

std::optional<std::string> read_trimmed(const std::string& path) {
    auto s = read_file(path);
    if (!s) return std::nullopt;
    return trim(*s);
}

std::optional<std::vector<std::string>> list_dir(const std::string& path) {
    DIR* d = ::opendir(path.c_str());
    if (!d) return std::nullopt;
    std::vector<std::string> out;
    while (struct dirent* e = ::readdir(d)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        out.emplace_back(e->d_name);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> split_ws(std::string_view s) {
    std::vector<std::string> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        if (i >= n) break;
        size_t j = i;
        while (j < n && !(s[j] == ' ' || s[j] == '\t' || s[j] == '\n' || s[j] == '\r')) ++j;
        out.emplace_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

std::vector<std::string> split_char(std::string_view s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i == s.size() || s[i] == sep) {
            out.emplace_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    return out;
}

std::string first_token(std::string_view s) {
    auto p = split_ws(s);
    return p.empty() ? std::string() : p[0];
}

std::optional<u64> parse_u64(std::string_view s) {
    if (s.empty()) return std::nullopt;
    u64 v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        u64 nv = v * 10 + static_cast<u64>(c - '0');
        if (nv < v) return std::nullopt;
        v = nv;
    }
    return v;
}

std::optional<i64> parse_i64(std::string_view s) {
    if (s.empty()) return std::nullopt;
    bool neg = false;
    size_t i = 0;
    if (s[0] == '-') { neg = true; i = 1; }
    else if (s[0] == '+') { i = 1; }
    if (i >= s.size()) return std::nullopt;
    u64 v = 0;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (c < '0' || c > '9') return std::nullopt;
        u64 nv = v * 10 + static_cast<u64>(c - '0');
        if (nv < v) return std::nullopt;
        v = nv;
    }
    if (neg) {
        if (v > static_cast<u64>(INT64_MAX) + 1ULL) return std::nullopt;
        return -static_cast<i64>(v);
    }
    if (v > static_cast<u64>(INT64_MAX)) return std::nullopt;
    return static_cast<i64>(v);
}

std::optional<double> parse_double(std::string_view s) {
    std::string tmp(s);
    char* end = nullptr;
    errno = 0;
    double v = std::strtod(tmp.c_str(), &end);
    if (end == tmp.c_str() || errno == ERANGE) return std::nullopt;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') return std::nullopt;
    return v;
}

std::string format_double(double v, int prec) {
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os << std::setprecision(prec) << v;
    return os.str();
}

// ---------------------------------------------------------------------------
// /proc/<pid>/stat
// ---------------------------------------------------------------------------
// Layout (see proc(5)):
//  0 pid
//  1 comm            (in parentheses; may contain spaces and parentheses!)
//  2 state
//  3 ppid
//  4 pgrp
//  5 session
//  6 tty_nr
//  7 tpgid
//  8 flags
//  9 minflt
// 10 cminflt
// 11 majflt
// 12 cmajflt
// 13 utime
// 14 stime
// 15 cutime
// 16 cstime
// 17 priority
// 18 nice
// 19 num_threads
// 20 itrealvalue
// 21 starttime
// 22 vsize
// 23 rss
// 24 rsslim
// 25 startcode
// 26 endcode
// 27 startstack
// 28 kstkesp
// 29 kstkeip
// 30 signal
// 31 blocked
// 32 sigignore
// 33 sigcatch
// 34 wchan
// 35 nswap
// 36 cnswap
// 37 exit_signal
// 38 processor
// 39 rt_priority
// 40 policy
// 41 delayacct_blkio_ticks
// 42 guest_time
// 43 cguest_time
std::optional<ProcessInfo> parse_proc_stat(std::string_view content) {
    // comm is enclosed in the first '(' and the *last* ')' of the line.
    size_t lp = content.find('(');
    size_t rp = content.rfind(')');
    if (lp == std::string_view::npos || rp == std::string_view::npos || rp < lp) return std::nullopt;

    ProcessInfo p;
    auto pid_s = parse_i64(trim(content.substr(0, lp)));
    if (!pid_s) return std::nullopt;
    p.pid = static_cast<int>(*pid_s);
    p.name = std::string(content.substr(lp + 1, rp - lp - 1));

    // Fields after ')' start with state (index 2 in the full field list).
    std::string_view rest = content.substr(rp + 1);
    auto f = split_ws(rest);
    if (f.size() < 22) return std::nullopt; // need through field 23 (rss)

    auto get = [&](size_t idx) -> std::string_view { return f[idx]; };
    p.state = get(0).empty() ? '?' : get(0)[0];
    auto ppid = parse_i64(get(1));      if (ppid) p.ppid = static_cast<int>(*ppid);
    auto ut = parse_u64(get(11));       if (ut) p.utime = *ut;
    auto st = parse_u64(get(12));       if (st) p.stime = *st;
    auto cu = parse_u64(get(13));       if (cu) p.cutime = *cu;
    auto cs = parse_u64(get(14));       if (cs) p.cstime = *cs;
    auto pr = parse_i64(get(15));       if (pr) p.priority = static_cast<int>(*pr);
    auto ni = parse_i64(get(16));       if (ni) p.nice = static_cast<int>(*ni);
    auto th = parse_i64(get(17));       if (th) p.threads = static_cast<int>(*th);
    auto stt = parse_u64(get(19));      if (stt) p.starttime = *stt;
    auto vs = parse_u64(get(20));       if (vs) p.vsize = *vs;
    auto rss = parse_u64(get(21));      if (rss) p.rss_pages = *rss;

    if (f.size() > 36) { auto cpu = parse_i64(get(36)); if (cpu) p.last_cpu = static_cast<int>(*cpu); }
    if (f.size() > 37) { auto rtp = parse_i64(get(37)); if (rtp) p.rt_priority = static_cast<int>(*rtp); }
    return p;
}

// ---------------------------------------------------------------------------
// /proc/<pid>/status
// ---------------------------------------------------------------------------
void parse_proc_status(std::string_view content, ProcessInfo& p) {
    for (const auto& line : split_char(content, '\n')) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string val = trim(std::string_view(line).substr(colon + 1));
        if (key == "Name") {
            if (p.name.empty()) p.name = val;
        } else if (key == "State") {
            if (!val.empty()) p.state = val[0];
        } else if (key == "PPid") {
            if (auto v = parse_i64(val)) p.ppid = static_cast<int>(*v);
        } else if (key == "Uid") {
            auto parts = split_ws(val);
            if (!parts.empty()) { if (auto v = parse_u64(parts[0])) p.uid = static_cast<uid_t>(*v); }
        } else if (key == "Gid") {
            auto parts = split_ws(val);
            if (!parts.empty()) { if (auto v = parse_u64(parts[0])) p.gid = static_cast<gid_t>(*v); }
        } else if (key == "Threads") {
            if (auto v = parse_i64(val)) p.threads = static_cast<int>(*v);
        } else if (key == "VmRSS") {
            if (auto v = parse_u64(first_token(val))) p.vm_rss_kb = *v;
        } else if (key == "VmHWM") {
            if (auto v = parse_u64(first_token(val))) p.vm_hwm_kb = *v;
        } else if (key == "VmSwap") {
            if (auto v = parse_u64(first_token(val))) p.vm_swap_kb = *v;
        }
    }
}

// ---------------------------------------------------------------------------
// /proc/<pid>/io
// ---------------------------------------------------------------------------
void parse_proc_io(std::string_view content, ProcessInfo& p) {
    for (const auto& line : split_char(content, '\n')) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string val = trim(std::string_view(line).substr(colon + 1));
        auto v = parse_u64(val);
        if (!v) continue;
        if (key == "read_bytes") { p.read_bytes = *v; p.io_available = true; }
        else if (key == "write_bytes") { p.write_bytes = *v; p.io_available = true; }
        else if (key == "cancelled_write_bytes") p.cancelled_write_bytes = *v;
    }
}

// ---------------------------------------------------------------------------
// /proc/<pid>/smaps_rollup
// ---------------------------------------------------------------------------
void parse_smaps_rollup(std::string_view content, ProcessInfo& p) {
    for (const auto& line : split_char(content, '\n')) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string val = trim(std::string_view(line).substr(colon + 1));
        auto v = parse_u64(first_token(val));
        if (!v) continue;
        if (key == "Pss") p.pss_kb = *v;
        else if (key == "Pss_Anon") p.pss_anon_kb = *v;
        else if (key == "Pss_File") p.pss_file_kb = *v;
    }
}

std::string parse_cmdline(std::string_view content) {
    // argv is NUL-separated; argv[0] and env follow. Drop trailing NULs.
    while (!content.empty() && content.back() == '\0') content.remove_suffix(1);
    std::string out;
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\0') out.push_back(' ');
        else out.push_back(content[i]);
    }
    return out;
}

// ---------------------------------------------------------------------------
// /proc/stat
// ---------------------------------------------------------------------------
SystemCpu parse_cpu_stat_line(std::string_view line) {
    SystemCpu c;
    auto f = split_ws(line);
    if (f.size() < 5 || f[0] != "cpu") return c;
    auto at = [&](size_t i, u64& dst) { if (i < f.size()) { if (auto v = parse_u64(f[i])) dst = *v; } };
    at(1, c.user); at(2, c.nice); at(3, c.system); at(4, c.idle); at(5, c.iowait);
    at(6, c.irq); at(7, c.softirq); at(8, c.steal); at(9, c.guest); at(10, c.guest_nice);
    return c;
}

std::optional<SystemCpu> parse_proc_stat_cpu(std::string_view content) {
    for (const auto& line : split_char(content, '\n')) {
        if (line.rfind("cpu ", 0) == 0) return parse_cpu_stat_line(line);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// /proc/meminfo
// ---------------------------------------------------------------------------
MemoryInfo parse_meminfo(std::string_view content) {
    MemoryInfo m;
    for (const auto& line : split_char(content, '\n')) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string val = trim(std::string_view(line).substr(colon + 1));
        auto parts = split_ws(val);
        if (parts.empty()) continue;
        auto v = parse_u64(parts[0]);
        if (!v) continue;
        u64 n = *v;
        if (key == "MemTotal") m.mem_total_kb = n;
        else if (key == "MemFree") m.mem_free_kb = n;
        else if (key == "MemAvailable") m.mem_available_kb = n;
        else if (key == "Buffers") m.buffers_kb = n;
        else if (key == "Cached") m.cached_kb = n;
        else if (key == "SReclaimable") m.sreclaimable_kb = n;
        else if (key == "Shmem") m.shmem_kb = n;
        else if (key == "AnonPages") m.anon_pages_kb = n;
        else if (key == "Dirty") m.dirty_kb = n;
        else if (key == "Writeback") m.writeback_kb = n;
        else if (key == "Slab") m.slab_kb = n;
        else if (key == "PageTables") m.page_tables_kb = n;
        else if (key == "KernelStack") m.kernel_stack_kb = n;
        else if (key == "VmallocUsed") m.vmalloc_used_kb = n;
        else if (key == "Committed_AS") m.committed_as_kb = n;
        else if (key == "CommitLimit") m.commit_limit_kb = n;
        else if (key == "SwapTotal") m.swap_total_kb = n;
        else if (key == "SwapFree") m.swap_free_kb = n;
        else if (key == "SwapCached") m.swap_cached_kb = n;
        else if (key == "Zswap") m.zswap_kb = n;
        else if (key == "Zswapped") m.zswapped_kb = n;
        else if (key == "HugePages_Total") m.hugepages_total = n;
        else if (key == "HugePages_Free") m.hugepages_free = n;
        else if (key == "HugePages_Rsvd") m.hugepages_rsvd = n;
        else if (key == "HugePages_Surp") m.hugepages_surp = n;
        else if (key == "Hugepagesize") m.hugepagesize_kb = n;
        else if (key == "Hugetlb") m.hugetlb_kb = n;
        else if (key == "AnonHugePages") m.anon_hugepages_kb = n;
        else if (key == "ShmemHugePages") m.shmem_hugepages_kb = n;
        else if (key == "FileHugePages") m.file_hugepages_kb = n;
    }
    // MemAvailable may be missing on very old kernels; approximate.
    if (m.mem_available_kb == 0 && m.mem_total_kb > 0) {
        m.mem_available_kb = m.mem_free_kb + m.buffers_kb + m.cached_kb;
    }
    return m;
}

// /proc/swaps: header line then "Filename Type Size Used Priority"
void parse_swaps(std::string_view content, MemoryInfo& m) {
    bool first = true;
    u64 total = 0, used = 0;
    for (const auto& line : split_char(content, '\n')) {
        if (first) { first = false; continue; }
        auto f = split_ws(line);
        if (f.size() < 4) continue;
        // Size/Used are in KiB.
        if (auto sz = parse_u64(f[2])) total += *sz;
        if (auto us = parse_u64(f[3])) used += *us;
    }
    // Only override when meminfo didn't provide numbers (keeps meminfo authoritative).
    if (m.swap_total_kb == 0 && total > 0) {
        m.swap_total_kb = total;
        m.swap_free_kb = total > used ? total - used : 0;
    }
}

// /sys/block/zramN/mm_stat is space-separated integers (no keys), kernel-version dependent:
//   orig_data_size compr_data_size mem_used_total mem_limit mem_used_max same_pages pages_compacted
//   huge_pages huge_pages_since
// We also accept the key:value form from /sys/block/zramN/stat (reads/writes).
void parse_zram_mm_stat(std::string_view content, MemoryInfo::Zram& z) {
    auto f = split_ws(content);
    // mm_stat has >= 3 numeric fields; treat first three positionally.
    if (f.size() >= 3) {
        if (auto a = parse_u64(f[0])) z.orig_data_size = *a;
        if (auto b = parse_u64(f[1])) z.compr_data_size = *b;
        if (auto c = parse_u64(f[2])) z.mem_used_total = *c;
    }
}

// ---------------------------------------------------------------------------
// /proc/diskstats
// ---------------------------------------------------------------------------
DiskInfo parse_diskstats_line(std::string_view line) {
    DiskInfo d;
    auto f = split_ws(line);
    if (f.size() < 14) return d;
    auto at = [&](size_t i, u64& dst) { if (i < f.size()) { if (auto v = parse_u64(f[i])) dst = *v; } };
    if (auto v = parse_u64(f[0])) d.major = static_cast<unsigned>(*v);
    if (auto v = parse_u64(f[1])) d.minor = static_cast<unsigned>(*v);
    d.name = f[2];
    at(3, d.reads_completed); at(4, d.reads_merged); at(5, d.sectors_read); at(6, d.read_ms);
    at(7, d.writes_completed); at(8, d.writes_merged); at(9, d.sectors_written); at(10, d.write_ms);
    at(11, d.in_flight); at(12, d.io_ms); at(13, d.weighted_io_ms);
    at(14, d.discards_completed); at(15, d.discards_merged); at(16, d.sectors_discarded); at(17, d.discard_ms);
    at(18, d.flushes_completed); at(19, d.flush_ms);
    // Heuristic: names ending in a digit are usually partitions (sda1, nvme0n1p2);
    // nvme0n1 itself ends in a digit though, so we treat "pN" suffix or a
    // single trailing digit on a name that has no "n<digits>" device part.
    // We leave precise partition detection to collect_disks (sysfs), but do a
    // best-effort here for standalone parsing.
    return d;
}

std::vector<DiskInfo> parse_diskstats(std::string_view content) {
    std::vector<DiskInfo> out;
    for (const auto& line : split_char(content, '\n')) {
        auto d = parse_diskstats_line(line);
        if (!d.name.empty()) out.push_back(std::move(d));
    }
    return out;
}

// ---------------------------------------------------------------------------
// /proc/net/dev
// ---------------------------------------------------------------------------
// Format:
//   Inter-|   Receive                                                |  Transmit
//    face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed
//   eth0: 123 456 0 0 0 0 0 0 789 10 0 0 0 0 0 0
NetInterface parse_net_dev_line(std::string_view line) {
    NetInterface n;
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) return n;
    n.name = trim(line.substr(0, colon));
    if (n.name.empty()) return n;
    auto f = split_ws(line.substr(colon + 1));
    if (f.size() < 16) return n;
    auto at = [&](size_t i, u64& dst) { if (i < f.size()) { if (auto v = parse_u64(f[i])) dst = *v; } };
    at(0, n.rx_bytes); at(1, n.rx_packets); at(2, n.rx_errs); at(3, n.rx_drop);
    at(4, n.rx_fifo); at(5, n.rx_frame); at(6, n.rx_compressed); at(7, n.rx_multicast);
    at(8, n.tx_bytes); at(9, n.tx_packets); at(10, n.tx_errs); at(11, n.tx_drop);
    at(12, n.tx_fifo); at(13, n.tx_colls); at(14, n.tx_carrier); at(15, n.tx_compressed);
    return n;
}

std::vector<NetInterface> parse_net_dev(std::string_view content) {
    std::vector<NetInterface> out;
    for (const auto& line : split_char(content, '\n')) {
        if (line.find(':') == std::string::npos) continue;
        auto n = parse_net_dev_line(line);
        if (!n.name.empty()) out.push_back(std::move(n));
    }
    return out;
}

// ---------------------------------------------------------------------------
// lsblk -J parser (tiny hand-rolled JSON reader — avoids a JSON dependency)
// ---------------------------------------------------------------------------
namespace {

class JsonReader {
public:
    explicit JsonReader(std::string_view s) : s_(s) {}
    void skip_ws() { while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_; }
    bool eof() { skip_ws(); return i_ >= s_.size(); }
    char peek() { skip_ws(); return i_ < s_.size() ? s_[i_] : '\0'; }
    bool consume(char c) { skip_ws(); if (i_ < s_.size() && s_[i_] == c) { ++i_; return true; } return false; }

    std::string read_string() {
        skip_ws();
        std::string out;
        if (i_ >= s_.size() || s_[i_] != '"') return out;
        ++i_;
        while (i_ < s_.size()) {
            char c = s_[i_++];
            if (c == '"') break;
            if (c == '\\' && i_ < s_.size()) {
                char e = s_[i_++];
                switch (e) {
                    case 'n': out.push_back('\n'); break;
                    case 't': out.push_back('\t'); break;
                    case 'r': out.push_back('\r'); break;
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'u': {
                        // \uXXXX -> skip 4 hex digits; encode as '?'
                        if (i_ + 4 <= s_.size()) {
                            unsigned cp = 0;
                            for (int k = 0; k < 4; ++k) {
                                char h = s_[i_ + k];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                            }
                            i_ += 4;
                            if (cp < 0x80) out.push_back(static_cast<char>(cp));
                            else if (cp < 0x800) {
                                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            } else {
                                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    // Reads any scalar (string/number/true/false/null) as a raw token.
    std::string read_scalar() {
        skip_ws();
        if (i_ >= s_.size()) return {};
        if (s_[i_] == '"') return read_string();
        size_t j = i_;
        while (j < s_.size() && s_[j] != ',' && s_[j] != '}' && s_[j] != ']' &&
               s_[j] != ' ' && s_[j] != '\t' && s_[j] != '\n' && s_[j] != '\r') ++j;
        std::string tok(s_.substr(i_, j - i_));
        i_ = j;
        return tok;
    }

    void skip_value() {
        char c = peek();
        if (c == '"') { read_string(); return; }
        if (c == '{') {
            consume('{');
            if (consume('}')) return;
            for (;;) {
                read_string();
                consume(':');
                skip_value();
                if (consume(',')) continue;
                consume('}');
                break;
            }
            return;
        }
        if (c == '[') {
            consume('[');
            if (consume(']')) return;
            for (;;) {
                skip_value();
                if (consume(',')) continue;
                consume(']');
                break;
            }
            return;
        }
        read_scalar();
    }

    // Reads an object, calling on_kv(key, raw_value) for scalar members.
    // Nested objects/arrays are handed to on_nested(key) as a callback that
    // the caller can use to parse children.
    template <class OnKV, class OnNested>
    void read_object(OnKV on_kv, OnNested on_nested) {
        consume('{');
        if (consume('}')) return;
        for (;;) {
            std::string key = read_string();
            consume(':');
            char c = peek();
            if (c == '{' || c == '[') {
                on_nested(key);
            } else {
                on_kv(key, read_scalar());
            }
            if (consume(',')) continue;
            consume('}');
            break;
        }
    }

    std::string_view raw() const { return s_; }
    size_t pos() const { return i_; }
    void set_pos(size_t p) { i_ = p; }

private:
    std::string_view s_;
    size_t i_ = 0;
};

static bool parse_bool_tok(const std::string& t, bool& out) {
    if (t == "true") { out = true; return true; }
    if (t == "false") { out = false; return true; }
    return false;
}

// Parses "57,3G" / "476.9G" / "512M" style lsblk sizes (locale-dependent decimal).
static std::optional<u64> parse_lsblk_size(const std::string& s) {
    std::string t = trim(s);
    if (t.empty()) return std::nullopt;
    char unit = 0;
    size_t end = t.size();
    if (!(t.back() >= '0' && t.back() <= '9')) { unit = t.back(); end = t.size() - 1; }
    std::string num = t.substr(0, end);
    // Normalize decimal comma to dot.
    for (char& c : num) if (c == ',') c = '.';
    auto v = parse_double(num);
    if (!v) return std::nullopt;
    double mult = 1.0;
    switch (unit) {
        case 'B': case 0: mult = 1.0; break;
        case 'K': mult = 1024.0; break;
        case 'M': mult = 1024.0 * 1024; break;
        case 'G': mult = 1024.0 * 1024 * 1024; break;
        case 'T': mult = 1024.0 * 1024 * 1024 * 1024; break;
        case 'P': mult = 1024.0 * 1024 * 1024 * 1024 * 1024; break;
        default: return std::nullopt;
    }
    return static_cast<u64>(*v * mult);
}

} // namespace

std::vector<LsblkEntry> parse_lsblk_json(std::string_view json) {
    std::vector<LsblkEntry> out;
    JsonReader r(json);
    if (!r.consume('{')) return out;

    // Walk top-level object; find "blockdevices": [ ... ]
    while (!r.eof()) {
        if (r.peek() == '}') { r.consume('}'); break; }
        std::string key = r.read_string();
        if (key.empty()) break;
        r.consume(':');
        if (key == "blockdevices" && r.peek() == '[') {
            r.consume('[');
            while (!r.eof()) {
                if (r.consume(']')) break;
                if (r.peek() != '{') { r.skip_value(); r.consume(','); continue; }
                LsblkEntry e;
                r.read_object(
                    [&](const std::string& k, const std::string& v) {
                        if (k == "name") e.name = v;
                        else if (k == "model") e.model = trim(v);
                        else if (k == "vendor") e.vendor = trim(v);
                        else if (k == "tran") e.tran = v;
                        else if (k == "serial") e.serial = v;
                        else if (k == "type") e.type = v;
                        else if (k == "rota") { bool b; if (parse_bool_tok(v, b)) e.rotational = b; }
                        else if (k == "size") { if (auto sz = parse_lsblk_size(v)) e.size_bytes = sz; }
                    },
                    [&](const std::string&) { r.skip_value(); });
                if (!e.name.empty()) out.push_back(std::move(e));
                r.consume(',');
            }
        } else {
            r.skip_value();
        }
        r.consume(',');
    }
    return out;
}

// ---------------------------------------------------------------------------
// Collectors
// ---------------------------------------------------------------------------
std::optional<ProcessInfo> collect_process(int pid, const Roots& roots, bool with_pss, bool with_threads) {
    std::string base = roots.proc + "/" + std::to_string(pid);
    auto stat = read_file(base + "/stat");
    if (!stat) return std::nullopt;
    auto p = parse_proc_stat(*stat);
    if (!p) return std::nullopt;
    p->pid = pid;

    if (auto status = read_file(base + "/status")) parse_proc_status(*status, *p);
    if (with_threads) {
        if (auto tids = list_dir(base + "/task")) {
            p->threads_available = true;
            for (const auto& t : *tids) {
                if (auto v = parse_i64(t)) p->thread_ids.push_back(static_cast<int>(*v));
            }
            std::sort(p->thread_ids.begin(), p->thread_ids.end());
            // The task directory is the ground truth for the thread count.
            if (!p->thread_ids.empty()) p->threads = static_cast<int>(p->thread_ids.size());
        }
    }
    if (auto cmd = read_file(base + "/cmdline")) p->cmdline = parse_cmdline(*cmd);
    if (p->cmdline.empty()) p->cmdline = "[" + p->name + "]";
    if (auto io = read_file(base + "/io")) parse_proc_io(*io, *p);
    if (with_pss) {
        if (auto sm = read_file(base + "/smaps_rollup")) parse_smaps_rollup(*sm, *p);
    }
    if (auto fds = list_dir(base + "/fd")) {
        p->fd_count = static_cast<int>(fds->size());
        p->fd_available = true;
    }
    return p;
}

std::vector<ProcessInfo> collect_processes(const Roots& roots, bool with_pss) {
    // smaps_rollup is expensive on large processes; when requested we read it
    // in a second pass for a given pid list (see Collector) rather than for
    // every process on every sample.
    std::vector<ProcessInfo> out;
    auto entries = list_dir(roots.proc);
    if (!entries) return out;
    for (const auto& name : *entries) {
        if (name.empty() || name[0] < '0' || name[0] > '9') continue;
        auto pid = parse_i64(name);
        if (!pid || *pid <= 0) continue;
        if (auto p = collect_process(static_cast<int>(*pid), roots, false)) {
            if (with_pss) {
                if (auto sm = read_file(roots.proc + "/" + name + "/smaps_rollup")) parse_smaps_rollup(*sm, *p);
            }
            out.push_back(std::move(*p));
        }
    }
    std::sort(out.begin(), out.end(), [](const ProcessInfo& a, const ProcessInfo& b) { return a.pid < b.pid; });
    return out;
}

SystemCpu collect_system_cpu(const Roots& roots) {
    auto s = read_file(roots.proc + "/stat");
    if (!s) return {};
    auto c = parse_proc_stat_cpu(*s);
    return c ? *c : SystemCpu{};
}

MemoryInfo collect_memory(const Roots& roots) {
    MemoryInfo m;
    if (auto s = read_file(roots.proc + "/meminfo")) m = parse_meminfo(*s);
    if (auto s = read_file(roots.proc + "/swaps")) parse_swaps(*s, m);
    // zram devices
    if (auto blocks = list_dir(roots.sys + "/block")) {
        for (const auto& b : *blocks) {
            if (b.rfind("zram", 0) != 0) continue;
            MemoryInfo::Zram z;
            z.name = b;
            std::string zdir = roots.sys + "/block/" + b;
            if (auto ds = read_trimmed(zdir + "/disksize")) { if (auto v = parse_u64(*ds)) z.disksize = *v; }
            if (auto st = read_file(zdir + "/mm_stat")) parse_zram_mm_stat(*st, z);
            if (auto st = read_file(zdir + "/stat")) {
                // stat: "num_reads num_writes ..." (first two fields)
                auto f = split_ws(*st);
                if (f.size() >= 2) {
                    if (auto a = parse_u64(f[0])) z.num_reads = *a;
                    if (auto b = parse_u64(f[1])) z.num_writes = *b;
                }
            }
            m.zram.push_back(std::move(z));
        }
    }
    return m;
}

// Reads a hwmon directory's temp*_input/label/max/crit, returning the composite
// sensor if present else the first available sensor.
static void read_hwmon_temps(const std::string& hwdir, std::optional<double>& temp_c,
                             std::optional<double>& temp_max_c, std::optional<double>& temp_crit_c,
                             std::string& label) {
    auto files = list_dir(hwdir);
    if (!files) return;
    std::optional<double> chosen;
    std::string chosen_label;
    std::optional<double> chosen_crit;
    for (const auto& f : *files) {
        if (f.rfind("temp", 0) != 0 || f.size() < 11 || f.substr(f.size() - 6) != "_input") continue;
        std::string prefix = f.substr(0, f.size() - 6); // e.g. temp1
        auto raw = read_trimmed(hwdir + "/" + f);
        if (!raw) continue;
        auto mv = parse_i64(*raw);
        if (!mv) continue;
        double c = static_cast<double>(*mv) / 1000.0;
        if (c < -100.0 || c > 200.0) continue; // implausible
        std::string lbl = read_trimmed(hwdir + "/" + prefix + "_label").value_or(prefix);
        if (!temp_max_c || c > *temp_max_c) temp_max_c = c;
        if (!chosen) {
            chosen = c;
            chosen_label = lbl;
            if (auto cr = read_trimmed(hwdir + "/" + prefix + "_crit")) {
                if (auto v = parse_i64(*cr)) chosen_crit = static_cast<double>(*v) / 1000.0;
            }
        }
        if (lbl == "Composite" && (!temp_c || *temp_c != c)) {
            // Prefer the composite sensor for the primary reading.
            chosen = c;
            chosen_label = lbl;
        }
    }
    if (chosen) {
        temp_c = chosen;
        label = chosen_label;
        if (chosen_crit) temp_crit_c = chosen_crit;
    }
}

static void fill_disk_sysfs(DiskInfo& d, const Roots& roots) {
    std::string dir = roots.sys + "/block/" + d.name;
    if (auto v = read_trimmed(dir + "/queue/rotational")) { if (auto n = parse_u64(*v)) d.rotational = (*n != 0); }
    if (auto v = read_trimmed(dir + "/size")) { if (auto n = parse_u64(*v)) d.size_bytes = *n * 512ULL; }
    if (auto v = read_trimmed(dir + "/removable")) { if (auto n = parse_u64(*v)) d.removable = (*n != 0); }
    std::string devdir = dir + "/device";
    if (auto v = read_trimmed(devdir + "/model")) d.model = trim(*v);
    if (auto v = read_trimmed(devdir + "/vendor")) d.vendor = *v;
    if (auto v = read_trimmed(devdir + "/serial")) d.serial = *v;

    // Transport detection: nvme vs sata vs usb
    struct stat st {};
    if (::lstat(devdir.c_str(), &st) == 0) {
        char buf[4096];
        ssize_t n = ::readlink(devdir.c_str(), buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            std::string link(buf);
            if (link.find("nvme") != std::string::npos) d.transport = "nvme";
            else if (link.find("usb") != std::string::npos) d.transport = "usb";
            else if (link.find("ata") != std::string::npos) d.transport = "sata";
            else if (link.find("virtio") != std::string::npos) d.transport = "virtio";
        }
    }
}

// Finds hwmon temperature sensors for a block device (e.g. NVMe).
// 1. /sys/block/<dev>/device/hwmon/hwmonN — the controller's own hwmon, which
//    is where the NVMe driver registers temp1 (Composite) / temp2 (Sensor 1).
// 2. /sys/block/<dev>/device/device/hwmon/hwmonN — some drivers put it one level deeper.
// 3. /sys/class/hwmon/hwmonN with name=="nvme" whose device link names this controller.
static void fill_disk_temps(DiskInfo& d, const Roots& roots) {
    std::optional<double> tc, tmax, tcrit;
    std::string lbl;
    std::string devdir = roots.sys + "/block/" + d.name + "/device";
    for (const std::string& hwpath : {devdir + "/hwmon", devdir + "/device/hwmon"}) {
        if (auto hwmons = list_dir(hwpath)) {
            for (const auto& h : *hwmons) read_hwmon_temps(hwpath + "/" + h, tc, tmax, tcrit, lbl);
        }
    }
    if (!tc) {
        // Fallback: scan /sys/class/hwmon for name=="nvme" and match device.
        if (auto hwmons = list_dir(roots.sys + "/class/hwmon")) {
            for (const auto& h : *hwmons) {
                std::string hdir = roots.sys + "/class/hwmon/" + h;
                auto nm = read_trimmed(hdir + "/name");
                if (!nm || *nm != "nvme") continue;
                char buf[4096];
                std::string devlink = hdir + "/device";
                ssize_t n = ::readlink(devlink.c_str(), buf, sizeof(buf) - 1);
                if (n <= 0) continue;
                buf[n] = '\0';
                // e.g. ../../nvme0 — match the block device's controller name (nvme0).
                std::string target(buf);
                if (d.name.rfind("nvme", 0) == 0) {
                    // controller name is device name without the trailing "nN"
                    size_t ns = d.name.find('n', 4);
                    std::string ctrl = ns == std::string::npos ? d.name : d.name.substr(0, ns);
                    if (target.find(ctrl) != std::string::npos) {
                        read_hwmon_temps(hdir, tc, tmax, tcrit, lbl);
                    }
                }
            }
        }
    }
    if (tc) {
        d.temp_c = tc;
        d.temp_max_c = tmax;
        d.temp_crit_c = tcrit;
        d.temp_label = lbl;
    }
}

std::vector<DiskInfo> collect_disks(const Roots& roots, bool use_lsblk) {
    std::vector<DiskInfo> out;
    auto raw = read_file(roots.proc + "/diskstats");
    if (!raw) return out;
    out = parse_diskstats(*raw);

    // Partition detection: whatever is not a whole disk in sysfs is a partition.
    for (auto& d : out) {
        d.is_partition = !is_whole_disk(d, roots);
    }

    // lsblk enrichment for models/transport/size/rotational
    std::map<std::string, LsblkEntry> lsb;
    if (use_lsblk && !roots.lsblk.empty()) {
        std::string cmd = "\"" + roots.lsblk + "\" -d -J -o NAME,MODEL,VENDOR,TRAN,SERIAL,ROTA,SIZE,TYPE 2>/dev/null";
        if (FILE* pipe = ::popen(cmd.c_str(), "r")) {
            std::string json;
            char buf[4096];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), pipe)) > 0) json.append(buf, n);
            ::pclose(pipe);
            for (auto& e : parse_lsblk_json(json)) lsb[e.name] = e;
        }
    }

    for (auto& d : out) {
        if (auto it = lsb.find(d.name); it != lsb.end()) {
            const auto& e = it->second;
            if (!e.model.empty()) d.model = e.model;
            if (!e.vendor.empty()) d.vendor = e.vendor;
            if (!e.tran.empty()) d.transport = e.tran;
            if (!e.serial.empty()) d.serial = e.serial;
            if (e.rotational) d.rotational = *e.rotational;
            if (e.size_bytes) d.size_bytes = *e.size_bytes;
        }
        // sysfs fills whatever lsblk did not (and is the only source for temps).
        fill_disk_sysfs(d, roots);
        fill_disk_temps(d, roots);
    }
    return out;
}

// A /sys/block/<name> directory means <name> is a whole disk; anything else
// that shows up in diskstats is a partition (or a virtual device like dm-0).
bool is_whole_disk(const DiskInfo& d, const Roots& roots) {
    struct stat st {};
    if (::stat((roots.sys + "/block/" + d.name).c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
    if (::stat((roots.sys + "/class/block/" + d.name).c_str(), &st) == 0) {
        return ::stat((roots.sys + "/class/block/" + d.name + "/partition").c_str(), &st) != 0;
    }
    return false;
}

// Maps a partition name to its parent disk: nvme0n1p2 -> nvme0n1, sda1 -> sda,
// mmcblk0p1 -> mmcblk0. Returns "" if the name doesn't match any known disk.
std::string disk_for_partition(const std::string& part, const std::vector<std::string>& disks) {
    for (const auto& d : disks) {
        if (d.empty() || part.size() <= d.size()) continue;
        if (part.compare(0, d.size(), d) != 0) continue;
        std::string suffix = part.substr(d.size());
        // nvme0n1 + p2, or sda + 1
        if (suffix[0] == 'p' || (suffix[0] >= '0' && suffix[0] <= '9')) return d;
    }
    return {};
}

std::vector<NetInterface> collect_net(const Roots& roots) {
    std::vector<NetInterface> out;
    auto raw = read_file(roots.proc + "/net/dev");
    if (!raw) return out;
    out = parse_net_dev(*raw);
    for (auto& n : out) {
        if (n.name == "lo") n.is_loopback = true;
        std::string ndir = roots.sys + "/class/net/" + n.name;
        n.operstate = read_trimmed(ndir + "/operstate").value_or("unknown");
        n.address = read_trimmed(ndir + "/address").value_or("");
        if (auto v = read_trimmed(ndir + "/mtu")) { if (auto x = parse_u64(*v)) n.mtu = *x; }
        if (auto v = read_trimmed(ndir + "/speed")) {
            if (auto x = parse_i64(*v)) { n.speed_mbps = static_cast<int>(*x); }
        }
        if (auto v = read_trimmed(ndir + "/duplex")) {
            if (*v == "full") n.duplex = 1;
            else if (*v == "half") n.duplex = 0;
        }
        struct stat st {};
        if (::lstat((ndir + "/wireless").c_str(), &st) == 0) n.is_wireless = true;
        if (::lstat((ndir + "/device").c_str(), &st) != 0) n.is_virtual = true;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Signal control
// ---------------------------------------------------------------------------
bool is_protected_pid(int pid, const ProtectionPolicy& policy) {
    if (pid <= 0) return true;
    if (policy.protected_pids.count(pid)) return true;
    if (policy.protect_self && pid == ::getpid() && !policy.allow_self) return true;
    if (policy.protect_parent && pid == ::getppid()) return true;
    return false;
}

std::optional<std::string> protection_reason(int pid, const Roots& roots, const ProtectionPolicy& policy) {
    if (pid <= 0) return "invalid pid";
    if (policy.protected_pids.count(pid)) return "critical pid " + std::to_string(pid);
    if (policy.protect_self && pid == ::getpid() && !policy.allow_self) return "refusing to signal self";
    if (policy.protect_parent && pid == ::getppid()) return "refusing to signal parent";
    // Name-based protection
    std::string base = roots.proc + "/" + std::to_string(pid);
    std::string name;
    if (auto s = read_file(base + "/stat")) {
        if (auto p = parse_proc_stat(*s)) name = p->name;
    }
    if (name.empty()) {
        if (auto c = read_trimmed(base + "/comm")) name = *c;
    }
    if (!name.empty()) {
        for (const auto& pn : policy.protected_names) {
            if (name == pn) return "protected process name '" + name + "'";
            // kworker/u16:1 etc.
            if (pn == "kworker" && name.rfind("kworker", 0) == 0) return "protected kernel worker '" + name + "'";
            if (pn == "migration" && name.rfind("migration", 0) == 0) return "protected kernel thread '" + name + "'";
        }
    }
    // Optional ownership guard: refuse to touch root-owned processes unless we
    // are root ourselves. Off by default (min_uid_protected == 0 means off).
    if (policy.min_uid_protected > 0 && ::geteuid() != 0) {
        struct stat st {};
        if (::stat((base + "/status").c_str(), &st) == 0 && st.st_uid < policy.min_uid_protected) {
            return "owned by uid " + std::to_string(st.st_uid) + " (protected)";
        }
    }
    return std::nullopt;
}

static SignalResult do_signal(int pid, int sig, const Roots& roots, const ProtectionPolicy& policy) {
    SignalResult r;
    if (auto why = protection_reason(pid, roots, policy)) {
        r.action = SigAction::ProtectedPid;
        r.err = EPERM;
        r.message = *why;
        return r;
    }
    if (sig <= 0 || sig >= 65) {
        r.action = SigAction::InvalidSignal;
        r.err = EINVAL;
        r.message = "invalid signal " + std::to_string(sig);
        return r;
    }
    long rc = ::syscall(SYS_kill, static_cast<pid_t>(pid), sig);
    if (rc == 0) {
        r.action = SigAction::Ok;
        r.message = "signal " + std::to_string(sig) + " sent to pid " + std::to_string(pid);
        return r;
    }
    r.err = errno;
    switch (errno) {
        case EPERM:
            r.action = SigAction::PermissionDenied;
            r.message = "permission denied for pid " + std::to_string(pid);
            break;
        case ESRCH:
            r.action = SigAction::NoSuchProcess;
            r.message = "no such process: pid " + std::to_string(pid);
            break;
        default:
            r.action = SigAction::Failed;
            r.message = "kill failed: " + std::string(std::strerror(errno));
            break;
    }
    return r;
}

SignalResult send_signal(int pid, int sig, const Roots& roots, const ProtectionPolicy& policy) {
    return do_signal(pid, sig, roots, policy);
}

SignalResult terminate_process(int pid, const Roots& roots, const ProtectionPolicy& policy) {
    return do_signal(pid, SIGTERM, roots, policy);
}

SignalResult kill_process(int pid, const Roots& roots, const ProtectionPolicy& policy) {
    return do_signal(pid, SIGKILL, roots, policy);
}

SignalResult renice_process(int pid, int nice_value, const Roots& roots, const ProtectionPolicy& policy) {
    SignalResult r;
    if (auto why = protection_reason(pid, roots, policy)) {
        r.action = SigAction::ProtectedPid;
        r.err = EPERM;
        r.message = *why;
        return r;
    }
    if (nice_value < policy.min_nice || nice_value > policy.max_nice) {
        r.action = SigAction::InvalidSignal;
        r.err = EINVAL;
        r.message = "nice value out of range [-20,19]: " + std::to_string(nice_value);
        return r;
    }
    // setpriority(2) is per-process; PRIO_PROCESS with who=pid.
    long rc = ::syscall(SYS_setpriority, PRIO_PROCESS, static_cast<id_t>(pid), nice_value);
    if (rc == 0) {
        r.action = SigAction::Ok;
        r.message = "reniced pid " + std::to_string(pid) + " to " + std::to_string(nice_value);
        return r;
    }
    r.err = errno;
    if (errno == EPERM || errno == EACCES) { r.action = SigAction::PermissionDenied; r.message = "permission denied renicing pid " + std::to_string(pid); }
    else if (errno == ESRCH) { r.action = SigAction::NoSuchProcess; r.message = "no such process: pid " + std::to_string(pid); }
    else { r.action = SigAction::Failed; r.message = std::string("setpriority failed: ") + std::strerror(errno); }
    return r;
}

// ---------------------------------------------------------------------------
// Stateful Collector
// ---------------------------------------------------------------------------
Collector::Snapshot Collector::sample(bool with_pss) {
    Snapshot s;
    s.when = std::chrono::steady_clock::now();
    ncpu_ = static_cast<int>(::sysconf(_SC_NPROCESSORS_ONLN));
    if (ncpu_ < 1) ncpu_ = 1;
    s.ncpu = ncpu_;

    s.cpu = collect_system_cpu(roots_);
    s.mem = collect_memory(roots_);
    s.processes = collect_processes(roots_, with_pss);
    s.disks = collect_disks(roots_, true);
    s.net = collect_net(roots_);

    double dt = 0.0;
    if (prev_) {
        dt = std::chrono::duration<double>(s.when - prev_->when).count();
        if (dt <= 0) dt = 1e-6;
        s.interval_s = dt;

        // System CPU
        u64 t0 = prev_->cpu.total(), t1 = s.cpu.total();
        u64 b0 = prev_->cpu.busy(), b1 = s.cpu.busy();
        u64 dtot = t1 > t0 ? t1 - t0 : 0;
        u64 dbusy = b1 > b0 ? b1 - b0 : 0;
        s.cpu_busy_percent = dtot ? 100.0 * static_cast<double>(dbusy) / static_cast<double>(dtot) : 0.0;
        s.per_core_percent = s.cpu_busy_percent;

        // Processes: CPU% and IO rates
        u64 hz = static_cast<u64>(::sysconf(_SC_CLK_TCK));
        if (hz == 0) hz = 100;
        for (auto& p : s.processes) {
            auto it = prev_proc_.find(p.pid);
            if (it != prev_proc_.end() && it->second.second == p.starttime) {
                u64 prev_ticks = it->second.first;
                u64 cur_ticks = p.total_cpu_ticks();
                u64 dticks = cur_ticks > prev_ticks ? cur_ticks - prev_ticks : 0;
                double cpu_s = static_cast<double>(dticks) / static_cast<double>(hz);
                p.cpu_percent = 100.0 * cpu_s / dt;               // relative to one core
                p.cpu_percent_total = p.cpu_percent / s.ncpu;      // relative to whole machine
            }
            if (with_pss && p.pss_kb == 0) {
                if (auto sm = read_file(roots_.proc + "/" + std::to_string(p.pid) + "/smaps_rollup"))
                    parse_smaps_rollup(*sm, p);
            }
            auto iit = prev_proc_io_.find(p.pid);
            if (iit != prev_proc_io_.end() && p.io_available) {
                u64 pr = iit->second.first, pw = iit->second.second;
                p.disk_read_bps = p.read_bytes > pr ? static_cast<double>(p.read_bytes - pr) / dt : 0.0;
                p.disk_write_bps = p.write_bytes > pw ? static_cast<double>(p.write_bytes - pw) / dt : 0.0;
            }
        }

        // Disk rates
        for (auto& d : s.disks) {
            auto it = prev_disk_.find(d.name);
            if (it == prev_disk_.end()) continue;
            u64 pr = it->second.first, pw = it->second.second;
            d.read_bytes_per_sec = d.read_bytes() > pr ? static_cast<double>(d.read_bytes() - pr) / dt : 0.0;
            d.write_bytes_per_sec = d.write_bytes() > pw ? static_cast<double>(d.write_bytes() - pw) / dt : 0.0;
            d.util_percent = 0.0; // computed below from io_ms delta if we stored it
        }
        // Disk utilization: use io_ms delta
        for (auto& d : s.disks) {
            // find prev disk stats for io_ms
            for (const auto& pd : prev_->disks) {
                if (pd.name == d.name) {
                    u64 dms = d.io_ms > pd.io_ms ? d.io_ms - pd.io_ms : 0;
                    d.util_percent = std::min(100.0, 100.0 * static_cast<double>(dms) / (dt * 1000.0));
                    break;
                }
            }
        }

        // Network rates
        for (auto& n : s.net) {
            auto it = prev_net_.find(n.name);
            if (it == prev_net_.end()) continue;
            u64 prx = it->second.first, ptx = it->second.second;
            n.rx_bytes_per_sec = n.rx_bytes > prx ? static_cast<double>(n.rx_bytes - prx) / dt : 0.0;
            n.tx_bytes_per_sec = n.tx_bytes > ptx ? static_cast<double>(n.tx_bytes - ptx) / dt : 0.0;
            if (n.speed_mbps > 0) {
                double cap = static_cast<double>(n.speed_mbps) * 1e6 / 8.0; // bytes/s
                double peak = std::max(n.rx_bytes_per_sec, n.tx_bytes_per_sec);
                n.link_util_percent = cap > 0 ? std::min(100.0, 100.0 * peak / cap) : 0.0;
            }
        }
    }

    // Store current as previous.
    prev_proc_.clear();
    prev_proc_io_.clear();
    for (const auto& p : s.processes) {
        prev_proc_[p.pid] = {p.total_cpu_ticks(), p.starttime};
        if (p.io_available) prev_proc_io_[p.pid] = {p.read_bytes, p.write_bytes};
    }
    prev_disk_.clear();
    for (const auto& d : s.disks) prev_disk_[d.name] = {d.read_bytes(), d.write_bytes()};
    prev_net_.clear();
    for (const auto& n : s.net) prev_net_[n.name] = {n.rx_bytes, n.tx_bytes};
    prev_ = s;
    return s;
}

// ---------------------------------------------------------------------------
// Text report
// ---------------------------------------------------------------------------
static std::string human_bytes(double b) {
    const char* u[] = {"B", "K", "M", "G", "T"};
    int i = 0;
    while (b >= 1024.0 && i < 4) { b /= 1024.0; ++i; }
    std::ostringstream os;
    os << std::fixed << std::setprecision(b < 10 ? 1 : 0) << b << u[i];
    return os.str();
}

std::string render_report(const Collector::Snapshot& s, bool show_all) {
    std::ostringstream os;
    os << "=== CPU ===\n";
    os << "Busy: " << format_double(s.cpu_busy_percent, 1) << "% over " << format_double(s.interval_s, 2)
       << "s (" << s.ncpu << " cores)\n";
    os << "\n=== MEMORY ===\n";
    const auto& m = s.mem;
    os << "Total: " << human_bytes(static_cast<double>(m.mem_total_kb) * 1024)
       << "  Used: " << human_bytes(static_cast<double>(m.used_kb()) * 1024)
       << " (" << format_double(m.used_percent(), 1) << "%)"
       << "  Avail: " << human_bytes(static_cast<double>(m.mem_available_kb) * 1024)
       << "  Cache: " << human_bytes(static_cast<double>(m.cache_kb()) * 1024) << "\n";
    os << "Swap: " << human_bytes(static_cast<double>(m.swap_total_kb) * 1024)
       << " total, " << human_bytes(static_cast<double>(m.swap_used_kb()) * 1024) << " used ("
       << format_double(m.swap_percent(), 1) << "%)\n";
    os << "Hugepages: " << m.hugepages_total << " total, " << m.hugepages_free << " free ("
       << m.hugepagesize_kb << " KiB each); AnonHugePages: "
       << human_bytes(static_cast<double>(m.anon_hugepages_kb) * 1024) << "\n";
    if (!m.zram.empty()) {
        os << "zram: ";
        for (const auto& z : m.zram) {
            os << z.name << " disksize=" << human_bytes(static_cast<double>(z.disksize))
               << " used=" << human_bytes(static_cast<double>(z.mem_used_total))
               << " compr=" << human_bytes(static_cast<double>(z.compr_data_size)) << "  ";
        }
        os << "\n";
    }

    os << "\n=== DISKS ===\n";
    os << std::left << std::setw(12) << "DEV" << std::setw(26) << "MODEL" << std::setw(8) << "TRAN"
       << std::setw(10) << "READ/s" << std::setw(10) << "WRITE/s" << std::setw(7) << "UTIL%"
       << std::setw(7) << "TEMP" << "\n";
    for (const auto& d : s.disks) {
        if (d.is_partition && !show_all) continue;
        os << std::setw(12) << d.name << std::setw(26) << (d.model.empty() ? "-" : d.model.substr(0, 25))
           << std::setw(8) << (d.transport.empty() ? "-" : d.transport)
           << std::setw(10) << human_bytes(d.read_bytes_per_sec)
           << std::setw(10) << human_bytes(d.write_bytes_per_sec)
           << std::setw(7) << format_double(d.util_percent, 1);
        if (d.temp_c) os << std::setw(7) << (format_double(*d.temp_c, 1) + "C");
        else os << std::setw(7) << "-";
        os << "\n";
    }

    os << "\n=== NETWORK ===\n";
    os << std::left << std::setw(14) << "IFACE" << std::setw(8) << "STATE" << std::setw(10) << "SPEED"
       << std::setw(12) << "RX/s" << std::setw(12) << "TX/s" << std::setw(8) << "UTIL%" << "\n";
    for (const auto& n : s.net) {
        os << std::setw(14) << n.name << std::setw(8) << n.operstate;
        if (n.speed_mbps > 0) os << std::setw(10) << (std::to_string(n.speed_mbps) + "Mbps");
        else os << std::setw(10) << "-";
        os << std::setw(12) << human_bytes(n.rx_bytes_per_sec)
           << std::setw(12) << human_bytes(n.tx_bytes_per_sec)
           << std::setw(8) << format_double(n.link_util_percent, 1) << "\n";
    }

    os << "\n=== PROCESSES (top 15 by CPU) ===\n";
    std::vector<const ProcessInfo*> procs;
    for (const auto& p : s.processes) procs.push_back(&p);
    std::sort(procs.begin(), procs.end(), [](const ProcessInfo* a, const ProcessInfo* b) {
        if (a->cpu_percent != b->cpu_percent) return a->cpu_percent > b->cpu_percent;
        return a->vm_rss_kb > b->vm_rss_kb;
    });
    os << std::left << std::setw(8) << "PID" << std::setw(20) << "NAME" << std::setw(7) << "CPU%"
       << std::setw(9) << "RSS" << std::setw(9) << "PSS" << std::setw(6) << "THR"
       << std::setw(5) << "NI" << std::setw(6) << "PRI" << std::setw(10) << "RD/s"
       << std::setw(10) << "WR/s" << "FD\n";
    size_t shown = 0;
    for (const auto* p : procs) {
        if (!show_all && shown >= 15) break;
        ++shown;
        os << std::setw(8) << p->pid << std::setw(20) << (p->name.size() > 19 ? p->name.substr(0, 19) : p->name)
           << std::setw(7) << format_double(p->cpu_percent, 1)
           << std::setw(9) << human_bytes(static_cast<double>(p->vm_rss_kb) * 1024)
           << std::setw(9) << (p->pss_kb ? human_bytes(static_cast<double>(p->pss_kb) * 1024) : std::string("-"))
           << std::setw(6) << p->threads
           << std::setw(5) << p->nice
           << std::setw(6) << p->priority
           << std::setw(10) << human_bytes(p->disk_read_bps)
           << std::setw(10) << human_bytes(p->disk_write_bps)
           << p->fd_count << "\n";
    }
    return os.str();
}

} // namespace procnet

#endif // PROC_NET_NO_IMPL

// ===========================================================================
// CLI
// ===========================================================================
#ifndef PROC_NET_NO_MAIN
static void print_usage(std::ostream& os) {
    os << "proc_net — Linux process/memory/disk/network collector\n"
          "Usage: proc_net [options]\n"
          "  -n, --iterations N   number of samples (default 1)\n"
          "  -i, --interval SEC   sample interval seconds (default 1.0)\n"
          "  -a, --all            show partitions and all processes\n"
          "  --threads            list thread ids per process\n"
          "  --proc-root DIR      read from DIR instead of /proc\n"
          "  --sys-root DIR       read from DIR instead of /sys\n"
          "  --term PID           send SIGTERM (critical PIDs protected)\n"
          "  --kill PID           send SIGKILL (critical PIDs protected)\n"
          "  --renice PID NICE    change nice value (critical PIDs protected)\n"
          "  -h, --help           this help\n";
}

int main(int argc, char** argv) {
    using namespace procnet;
    int iterations = 1;
    double interval = 1.0;
    bool all = false, want_threads = false;
    std::string mode; // term/kill/renice
    int pid = -1, nice_val = 0;
    Roots roots;

    auto die = [&](const std::string& msg) -> int {
        std::cerr << "proc_net: " << msg << "\n";
        print_usage(std::cerr);
        return 2;
    };

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) { std::cerr << "proc_net: missing argument for " << what << "\n"; std::exit(2); }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") { print_usage(std::cout); return 0; }
        else if (a == "-n" || a == "--iterations") iterations = std::atoi(next("iterations").c_str());
        else if (a == "-i" || a == "--interval") interval = std::atof(next("interval").c_str());
        else if (a == "-a" || a == "--all") all = true;
        else if (a == "--threads") want_threads = true;
        else if (a == "--proc-root") roots.proc = next("proc-root");
        else if (a == "--sys-root") roots.sys = next("sys-root");
        else if (a == "--term") { mode = "term"; pid = std::atoi(next("pid").c_str()); }
        else if (a == "--kill") { mode = "kill"; pid = std::atoi(next("pid").c_str()); }
        else if (a == "--renice") {
            mode = "renice";
            pid = std::atoi(next("pid").c_str());
            nice_val = std::atoi(next("nice").c_str());
        } else {
            return die("unknown option: " + a);
        }
    }

    if (!mode.empty()) {
        ProtectionPolicy policy;
        SignalResult r;
        if (mode == "term") r = terminate_process(pid, roots, policy);
        else if (mode == "kill") r = kill_process(pid, roots, policy);
        else r = renice_process(pid, nice_val, roots, policy);
        std::cout << r.message << "\n";
        return r.ok() ? 0 : 1;
    }

    iterations = std::max(1, iterations);
    if (interval < 0) interval = 0;
    Collector c(roots);
    Collector::Snapshot snap;
    for (int i = 0; i < iterations; ++i) {
        snap = c.sample(want_threads);
        if (i + 1 < iterations) std::this_thread::sleep_for(std::chrono::duration<double>(interval));
    }
    std::cout << render_report(snap, all);
    if (want_threads) {
        std::cout << "\n=== THREADS ===\n";
        for (const auto& p : snap.processes) {
            if (!p.threads_available) continue;
            std::cout << p.pid << " " << p.name << " (" << p.threads << "):";
            for (int t : p.thread_ids) std::cout << " " << t;
            std::cout << "\n";
        }
    }
    return 0;
}
#endif

// Unit tests live in proc_net_tests.cpp and are included here so they can use
// the implementation in this translation unit.
#ifdef PROC_NET_TESTS
#include "proc_net_tests.cpp"
#endif
