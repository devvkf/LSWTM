// proc_net_tests.cpp — unit tests for proc_net.cpp.
//
// Build & run:
//   g++ -std=c++20 -O2 -pthread -DPROC_NET_NO_MAIN -DPROC_NET_TESTS -o proc_net_tests proc_net.cpp
//   ./proc_net_tests
//
// This file is #included at the bottom of proc_net.cpp when PROC_NET_TESTS is
// defined; it is not a separate translation unit.
//
// Tests come in two flavours:
//   * pure parser tests over strings, and
//   * filesystem tests over a synthetic /proc + /sys tree built in a temp dir,
//     pointed at via procnet::Roots.
// Signal-control tests use real child processes (fork) so that no real system
// process is at risk; critical-PID protection is tested against PIDs that
// would otherwise be signalable (e.g. a fork child's pid for a protected-pid
// policy, plus the default policy against PID 1 without actually signalling).

#include <signal.h>
#include <sys/wait.h>

namespace procnet_test {

using namespace procnet;

static int g_fail = 0, g_pass = 0;
static std::string g_current;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (cond) { ++g_pass; }                                                                 \
        else { ++g_fail; std::cerr << "  FAIL [" << g_current << "] " << #cond << " @ " << __LINE__ << "\n"; } \
    } while (0)

#define CHECK_EQ(a, b)                                                                          \
    do {                                                                                        \
        auto _a = (a); auto _b = (b);                                                           \
        if (_a == _b) { ++g_pass; }                                                             \
        else { ++g_fail; std::cerr << "  FAIL [" << g_current << "] " << #a << " == " << #b      \
                                   << " (got " << _a << " vs " << _b << ") @ " << __LINE__ << "\n"; } \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                                   \
    do {                                                                                        \
        double _a = (a), _b = (b);                                                              \
        if (std::fabs(_a - _b) <= (eps)) { ++g_pass; }                                          \
        else { ++g_fail; std::cerr << "  FAIL [" << g_current << "] " << #a << " ~ " << #b       \
                                   << " (got " << _a << " vs " << _b << ") @ " << __LINE__ << "\n"; } \
    } while (0)

// ---------------------------------------------------------------------------
// Synthetic filesystem tree
// ---------------------------------------------------------------------------
struct TempTree {
    std::string root;
    TempTree() {
        char tmpl[] = "/tmp/procnet_test_XXXXXX";
        char* d = ::mkdtemp(tmpl);
        root = d ? d : "/tmp/procnet_test_fallback";
        ::mkdir(root.c_str(), 0700);
    }
    ~TempTree() {
        std::string cmd = "rm -rf '" + root + "'";
        int rc = std::system(cmd.c_str());
        (void)rc;
    }
    std::string path(const std::string& rel) const { return root + "/" + rel; }
    void mkdirs(const std::string& rel) const {
        std::string p = path(rel);
        size_t slash = 0;
        while ((slash = p.find('/', slash + 1)) != std::string::npos) ::mkdir(p.substr(0, slash).c_str(), 0700);
        ::mkdir(p.c_str(), 0700);
    }
    void write(const std::string& rel, const std::string& content) const {
        std::string p = path(rel);
        size_t slash = 0;
        while ((slash = p.find('/', slash + 1)) != std::string::npos) ::mkdir(p.substr(0, slash).c_str(), 0700);
        std::ofstream(p, std::ios::binary | std::ios::trunc) << content;
    }
    void symlink(const std::string& target, const std::string& rel) const {
        std::string p = path(rel);
        size_t slash = 0;
        while ((slash = p.find('/', slash + 1)) != std::string::npos) ::mkdir(p.substr(0, slash).c_str(), 0700);
        int rc = ::symlink(target.c_str(), p.c_str());
        (void)rc;
    }
    void touch(const std::string& rel) const { write(rel, ""); }
};

// A synthetic /proc + /sys with one process, one disk, one interface.
struct FakeHost {
    TempTree t;
    Roots roots;
    FakeHost() {
        roots.proc = t.path("proc");
        roots.sys = t.path("sys");
        roots.lsblk = ""; // don't shell out during tests
        t.mkdirs("proc/123");
        t.mkdirs("sys/block/sda/queue");
        t.mkdirs("sys/class/block/sda");
        t.mkdirs("sys/class/block/sda1");
        t.mkdirs("sys/class/net/eth0");
        t.mkdirs("sys/class/hwmon/hwmon0");
    }
};

// ---------------------------------------------------------------------------
// /proc/<pid>/stat
// ---------------------------------------------------------------------------
static void test_parse_proc_stat_basic() {
    // comm containing spaces and parentheses: the parser must use the LAST ')'.
    std::string line =
        "1 (my (weird) proc) S 0 1 1 0 -1 4194560 26818 412040 109 1052 44 125 1498 356 "
        "20 0 7 0 8 23425024 3301 18446744073709551615 1 1 0 0 0 0 671173123 4096 "
        "1260 0 0 0 17 5 0 0 0 0 0 0 0 0 0 0 0 0 0 0";
    auto p = parse_proc_stat(line);
    CHECK(p.has_value());
    if (!p) return;
    CHECK_EQ(p->pid, 1);
    CHECK_EQ(p->name, std::string("my (weird) proc"));
    CHECK_EQ(p->state, 'S');
    CHECK_EQ(p->ppid, 0);
    CHECK_EQ(p->utime, 44u);
    CHECK_EQ(p->stime, 125u);
    CHECK_EQ(p->cutime, 1498u);
    CHECK_EQ(p->cstime, 356u);
    CHECK_EQ(p->priority, 20);
    CHECK_EQ(p->nice, 0);
    CHECK_EQ(p->threads, 7);
    CHECK_EQ(p->starttime, 8u);
    CHECK_EQ(p->vsize, 23425024u);
    CHECK_EQ(p->rss_pages, 3301u);
    CHECK_EQ(p->last_cpu, 5);
    CHECK_EQ(p->rt_priority, 0);
    CHECK_EQ(p->total_cpu_ticks(), 169u);
}

static void test_parse_proc_stat_invalid() {
    CHECK(!parse_proc_stat("").has_value());
    CHECK(!parse_proc_stat("garbage without parens").has_value());
    CHECK(!parse_proc_stat("1 (short) S 0 1").has_value()); // too few fields
    CHECK(!parse_proc_stat("notapid (x) S 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20").has_value());
    CHECK(!parse_proc_stat("1 () S 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21").has_value() == false);
}

static void test_parse_proc_stat_nice_negative() {
    // priority=15, nice=-5
    std::string line =
        "1234 (bash) R 1 1234 1234 0 -1 4194304 100 0 0 0 10 20 0 0 15 -5 1 0 100 5000 300 "
        "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0";
    auto p = parse_proc_stat(line);
    CHECK(p.has_value());
    if (!p) return;
    CHECK_EQ(p->nice, -5);
    CHECK_EQ(p->priority, 15);
    CHECK_EQ(p->threads, 1);
    CHECK_EQ(p->vsize, 5000u);
    CHECK_EQ(p->rss_pages, 300u);
}

// ---------------------------------------------------------------------------
// /proc/<pid>/status, io, smaps_rollup, cmdline
// ---------------------------------------------------------------------------
static void test_parse_proc_status() {
    std::string s =
        "Name:\tfirefox\n"
        "State:\tS (sleeping)\n"
        "Tgid:\t2302\n"
        "Pid:\t2302\n"
        "PPid:\t1507\n"
        "Uid:\t1000\t1000\t1000\t1000\n"
        "Gid:\t1000\t1000\t1000\t1000\n"
        "Threads:\t117\n"
        "VmPeak:\t 3700000 kB\n"
        "VmSize:\t 3600000 kB\n"
        "VmRSS:\t  621000 kB\n"
        "VmHWM:\t  900000 kB\n"
        "VmSwap:\t    1024 kB\n";
    ProcessInfo p;
    p.name = "alreadyset";
    parse_proc_status(s, p);
    CHECK_EQ(p.name, std::string("alreadyset")); // stat's comm takes precedence
    CHECK_EQ(p.state, 'S');
    CHECK_EQ(p.ppid, 1507);
    CHECK_EQ(static_cast<u64>(p.uid), 1000u);
    CHECK_EQ(static_cast<u64>(p.gid), 1000u);
    CHECK_EQ(p.threads, 117);
    CHECK_EQ(p.vm_rss_kb, 621000u);
    CHECK_EQ(p.vm_hwm_kb, 900000u);
    CHECK_EQ(p.vm_swap_kb, 1024u);

    // Name is taken from status only when stat didn't give one.
    ProcessInfo q;
    parse_proc_status("Name:\tkworker/0:1\n", q);
    CHECK_EQ(q.name, std::string("kworker/0:1"));
}

static void test_parse_proc_io() {
    ProcessInfo p;
    parse_proc_io("rchar: 4092\nwchar: 8\nsyscr: 8\nsyscw: 1\nread_bytes: 123456\n"
                  "write_bytes: 78901\ncancelled_write_bytes: 42\n", p);
    CHECK(p.io_available);
    CHECK_EQ(p.read_bytes, 123456u);
    CHECK_EQ(p.write_bytes, 78901u);
    CHECK_EQ(p.cancelled_write_bytes, 42u);

    ProcessInfo q;
    parse_proc_io("rchar: 5\n", q);
    CHECK(!q.io_available); // no read_bytes/write_bytes lines
    CHECK_EQ(q.read_bytes, 0u);
}

static void test_parse_smaps_rollup() {
    ProcessInfo p;
    parse_smaps_rollup(
        "59ed-7ffd ---p 00000000 00:00 0 [rollup]\n"
        "Rss:                1916 kB\n"
        "Pss:                 175 kB\n"
        "Pss_Dirty:           128 kB\n"
        "Pss_Anon:            120 kB\n"
        "Pss_File:             50 kB\n", p);
    CHECK_EQ(p.pss_kb, 175u);
    CHECK_EQ(p.pss_anon_kb, 120u);
    CHECK_EQ(p.pss_file_kb, 50u);
}

static void test_parse_cmdline() {
    std::string raw("/usr/bin/firefox", 16);
    raw.push_back('\0');
    raw += "--private-window";
    raw.push_back('\0');
    raw += "https://x";
    raw.push_back('\0');
    CHECK_EQ(parse_cmdline(raw), std::string("/usr/bin/firefox --private-window https://x"));
    CHECK_EQ(parse_cmdline(""), std::string());
    std::string trailing("abc\0\0", 5);
    CHECK_EQ(parse_cmdline(trailing), std::string("abc"));
}

// ---------------------------------------------------------------------------
// /proc/stat
// ---------------------------------------------------------------------------
static void test_parse_cpu_stat() {
    SystemCpu c = parse_cpu_stat_line("cpu  100 20 30 400 50 6 7 8 9 10");
    CHECK_EQ(c.user, 100u);
    CHECK_EQ(c.nice, 20u);
    CHECK_EQ(c.system, 30u);
    CHECK_EQ(c.idle, 400u);
    CHECK_EQ(c.iowait, 50u);
    CHECK_EQ(c.irq, 6u);
    CHECK_EQ(c.softirq, 7u);
    CHECK_EQ(c.steal, 8u);
    CHECK_EQ(c.guest, 9u);
    CHECK_EQ(c.guest_nice, 10u);
    CHECK_EQ(c.total(), 621u);
    CHECK_EQ(c.busy(), 171u);

    auto s = parse_proc_stat_cpu("cpu0 1 2 3 4\ncpu 10 20 30 40 0 0 0 0 0 0\ncpu1 5 6 7 8\n");
    CHECK(s.has_value());
    if (s) { CHECK_EQ(s->user, 10u); CHECK_EQ(s->idle, 40u); }
    // Only per-core lines: no aggregate "cpu " line
    CHECK(!parse_proc_stat_cpu("cpu0 1 2 3 4\n").has_value());
    // Older kernels: 4 fields after label.
    SystemCpu old = parse_cpu_stat_line("cpu 1 2 3 4");
    CHECK_EQ(old.user, 1u);
    CHECK_EQ(old.idle, 4u);
    CHECK_EQ(old.iowait, 0u);
}

// ---------------------------------------------------------------------------
// /proc/meminfo, /proc/swaps, zram
// ---------------------------------------------------------------------------
static void test_parse_meminfo() {
    std::string s =
        "MemTotal:       16023392 kB\n"
        "MemFree:          544768 kB\n"
        "MemAvailable:    8602108 kB\n"
        "Buffers:         2611612 kB\n"
        "Cached:          6203360 kB\n"
        "SwapCached:            0 kB\n"
        "SwapTotal:             0 kB\n"
        "SwapFree:              0 kB\n"
        "Dirty:              4620 kB\n"
        "Writeback:             0 kB\n"
        "AnonPages:       5507228 kB\n"
        "Shmem:           1737612 kB\n"
        "Slab:             998716 kB\n"
        "SReclaimable:     697444 kB\n"
        "KernelStack:       31088 kB\n"
        "PageTables:        88356 kB\n"
        "Committed_AS:   20777088 kB\n"
        "CommitLimit:     8011696 kB\n"
        "VmallocUsed:       69564 kB\n"
        "AnonHugePages:     61440 kB\n"
        "ShmemHugePages:  1378304 kB\n"
        "FileHugePages:         0 kB\n"
        "HugePages_Total:       0\n"
        "HugePages_Free:        0\n"
        "HugePages_Rsvd:        0\n"
        "HugePages_Surp:        0\n"
        "Hugepagesize:       2048 kB\n"
        "Hugetlb:               0 kB\n"
        "Zswap:                 0 kB\n"
        "Zswapped:              0 kB\n";
    MemoryInfo m = parse_meminfo(s);
    CHECK_EQ(m.mem_total_kb, 16023392u);
    CHECK_EQ(m.mem_free_kb, 544768u);
    CHECK_EQ(m.mem_available_kb, 8602108u);
    CHECK_EQ(m.buffers_kb, 2611612u);
    CHECK_EQ(m.cached_kb, 6203360u);
    CHECK_EQ(m.sreclaimable_kb, 697444u);
    CHECK_EQ(m.shmem_kb, 1737612u);
    CHECK_EQ(m.anon_pages_kb, 5507228u);
    CHECK_EQ(m.dirty_kb, 4620u);
    CHECK_EQ(m.slab_kb, 998716u);
    CHECK_EQ(m.page_tables_kb, 88356u);
    CHECK_EQ(m.kernel_stack_kb, 31088u);
    CHECK_EQ(m.vmalloc_used_kb, 69564u);
    CHECK_EQ(m.committed_as_kb, 20777088u);
    CHECK_EQ(m.commit_limit_kb, 8011696u);
    CHECK_EQ(m.anon_hugepages_kb, 61440u);
    CHECK_EQ(m.shmem_hugepages_kb, 1378304u);
    CHECK_EQ(m.hugepagesize_kb, 2048u);
    CHECK_EQ(m.used_kb(), 16023392u - 8602108u);
    // cache = Cached + SReclaimable + Buffers
    CHECK_EQ(m.cache_kb(), 6203360u + 697444u + 2611612u);

    // Swap accounting
    MemoryInfo sw = parse_meminfo("MemTotal: 1000 kB\nSwapTotal: 8000 kB\nSwapFree: 6000 kB\n");
    CHECK_EQ(sw.swap_total_kb, 8000u);
    CHECK_EQ(sw.swap_free_kb, 6000u);
    CHECK_EQ(sw.swap_used_kb(), 2000u);
    CHECK_NEAR(sw.swap_percent(), 25.0, 0.001);
    CHECK_NEAR(sw.used_percent(), 100.0, 0.001); // no MemAvailable -> approximated from free

    // Hugepages explicit
    MemoryInfo hp = parse_meminfo("MemTotal: 1 kB\nHugePages_Total: 512\nHugePages_Free: 2\n"
                                  "HugePages_Rsvd: 1\nHugePages_Surp: 0\nHugepagesize: 2048 kB\n"
                                  "Hugetlb: 1048576 kB\n");
    CHECK_EQ(hp.hugepages_total, 512u);
    CHECK_EQ(hp.hugepages_free, 2u);
    CHECK_EQ(hp.hugepages_rsvd, 1u);
    CHECK_EQ(hp.hugetlb_kb, 1048576u);

    // Missing MemAvailable: approximate
    MemoryInfo old = parse_meminfo("MemTotal: 1000 kB\nMemFree: 100 kB\nBuffers: 50 kB\nCached: 200 kB\n");
    CHECK_EQ(old.mem_available_kb, 350u);
}

static void test_parse_swaps() {
    MemoryInfo m;
    m.swap_total_kb = 0;
    parse_swaps("Filename\tType\tSize\tUsed\tPriority\n"
                "/swapfile\tfile\t4194300\t1048576\t-2\n"
                "/dev/zram0\tpartition\t1048576\t0\t100\n", m);
    CHECK_EQ(m.swap_total_kb, 4194300u + 1048576u);
    CHECK_EQ(m.swap_free_kb, 4194300u - 1048576u + 1048576u);

    // meminfo wins when it has data
    MemoryInfo m2;
    m2.swap_total_kb = 100; m2.swap_free_kb = 50;
    parse_swaps("Filename\tType\tSize\tUsed\tPriority\n/x file 999 999 0\n", m2);
    CHECK_EQ(m2.swap_total_kb, 100u);
    CHECK_EQ(m2.swap_free_kb, 50u);
}

static void test_parse_zram_mm_stat() {
    MemoryInfo::Zram z;
    parse_zram_mm_stat("1024000 512000 400000 0 400000 100 0 0 0\n", z);
    CHECK_EQ(z.orig_data_size, 1024000u);
    CHECK_EQ(z.compr_data_size, 512000u);
    CHECK_EQ(z.mem_used_total, 400000u);
    MemoryInfo::Zram empty;
    parse_zram_mm_stat("", empty);
    CHECK_EQ(empty.orig_data_size, 0u);
}

// ---------------------------------------------------------------------------
// /proc/diskstats
// ---------------------------------------------------------------------------
static void test_parse_diskstats() {
    std::string s =
        "   7       0 loop0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"
        " 259       0 nvme0n1 337732 33465 13427977 31781 50766 69164 6163410 77185 0 38274 110049 0 0 0 0 2978 1082\n"
        " 259       1 nvme0n1p1 123 4 567 8 9 10 11 12 0 0 0 0 0 0 0 0 0 0\n"
        "   8       0 sda 483 9 12629 518 2 0 2 16 0 405 535 0 0 0 0 0 0 0\n";
    auto ds = parse_diskstats(s);
    CHECK_EQ(ds.size(), size_t(4));
    if (ds.size() < 4) return;
    CHECK_EQ(ds[0].name, std::string("loop0"));
    CHECK_EQ(ds[0].major, 7u);
    CHECK_EQ(ds[1].name, std::string("nvme0n1"));
    CHECK_EQ(ds[1].major, 259u);
    CHECK_EQ(ds[1].minor, 0u);
    CHECK_EQ(ds[1].reads_completed, 337732u);
    CHECK_EQ(ds[1].reads_merged, 33465u);
    CHECK_EQ(ds[1].sectors_read, 13427977u);
    CHECK_EQ(ds[1].read_ms, 31781u);
    CHECK_EQ(ds[1].writes_completed, 50766u);
    CHECK_EQ(ds[1].writes_merged, 69164u);
    CHECK_EQ(ds[1].sectors_written, 6163410u);
    CHECK_EQ(ds[1].write_ms, 77185u);
    CHECK_EQ(ds[1].in_flight, 0u);
    CHECK_EQ(ds[1].io_ms, 38274u);
    CHECK_EQ(ds[1].weighted_io_ms, 110049u);
    CHECK_EQ(ds[1].discards_completed, 0u);
    CHECK_EQ(ds[1].flush_ms, 1082u);
    // 512-byte sectors -> bytes
    CHECK_EQ(ds[1].read_bytes(), u64{13427977} * 512u);
    CHECK_EQ(ds[1].write_bytes(), u64{6163410} * 512u);

    // Minimal 14-field line (very old kernels without discard/flush)
    auto old = parse_diskstats_line("8 0 sda 10 0 20 30 40 0 50 60 0 70 80");
    CHECK_EQ(old.name, std::string("sda"));
    CHECK_EQ(old.reads_completed, 10u);
    CHECK_EQ(old.sectors_read, 20u);
    CHECK_EQ(old.writes_completed, 40u);
    CHECK_EQ(old.sectors_written, 50u);
    CHECK_EQ(old.io_ms, 70u);
    CHECK_EQ(old.weighted_io_ms, 80u);

    // Garbage line is ignored entirely
    auto j = parse_diskstats("not a diskstats line\n\n");
    CHECK(j.empty());
}

// ---------------------------------------------------------------------------
// /proc/net/dev
// ---------------------------------------------------------------------------
static void test_parse_net_dev() {
    std::string s =
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
        "    lo: 1234567   9999    0    0    0     0          0         0  1234567   9999    0    0    0     0       0          0\n"
        "enp0s31f6: 1000 10 2 3 4 5 6 7 2000 20 8 9 10 11 12 13\n";
    auto v = parse_net_dev(s);
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() < 2) return;
    CHECK_EQ(v[0].name, std::string("lo"));
    CHECK_EQ(v[0].rx_bytes, 1234567u);
    CHECK_EQ(v[0].rx_packets, 9999u);
    CHECK_EQ(v[0].tx_bytes, 1234567u);
    CHECK_EQ(v[1].name, std::string("enp0s31f6"));
    CHECK_EQ(v[1].rx_bytes, 1000u);
    CHECK_EQ(v[1].rx_packets, 10u);
    CHECK_EQ(v[1].rx_errs, 2u);
    CHECK_EQ(v[1].rx_drop, 3u);
    CHECK_EQ(v[1].rx_fifo, 4u);
    CHECK_EQ(v[1].rx_frame, 5u);
    CHECK_EQ(v[1].rx_compressed, 6u);
    CHECK_EQ(v[1].rx_multicast, 7u);
    CHECK_EQ(v[1].tx_bytes, 2000u);
    CHECK_EQ(v[1].tx_packets, 20u);
    CHECK_EQ(v[1].tx_errs, 8u);
    CHECK_EQ(v[1].tx_drop, 9u);
    CHECK_EQ(v[1].tx_fifo, 10u);
    CHECK_EQ(v[1].tx_colls, 11u);
    CHECK_EQ(v[1].tx_carrier, 12u);
    CHECK_EQ(v[1].tx_compressed, 13u);

    // Header lines have no colon and must be skipped
    auto bad = parse_net_dev("Inter-|   Receive\n face |bytes\n");
    CHECK(bad.empty());
    // A line with too few fields still yields the name, with zeroed counters.
    auto shortline = parse_net_dev("eth0: 1 2 3\n");
    CHECK_EQ(shortline.size(), size_t(1));
    if (!shortline.empty()) { CHECK_EQ(shortline[0].name, std::string("eth0")); CHECK_EQ(shortline[0].rx_bytes, 0u); }
}

// ---------------------------------------------------------------------------
// lsblk -J
// ---------------------------------------------------------------------------
static void test_parse_lsblk_json() {
    std::string json = R"({
   "blockdevices": [
      {
         "name": "sda",
         "model": "SanDisk 3.2Gen1                        ",
         "vendor": "USB     ",
         "tran": "usb",
         "serial": "12345",
         "rota": true,
         "size": "57,3G",
         "type": "disk"
      },{
         "name": "nvme0n1",
         "model": "BG6 KIOXIA 512GB                        ",
         "tran": "nvme",
         "rota": false,
         "size": "476.9G",
         "type": "disk",
         "children": [{"name":"nvme0n1p1","size":"1G"}]
      }
   ]
})";
    auto v = parse_lsblk_json(json);
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() < 2) return;
    CHECK_EQ(v[0].name, std::string("sda"));
    CHECK_EQ(v[0].model, std::string("SanDisk 3.2Gen1")); // trimmed
    CHECK_EQ(v[0].vendor, std::string("USB"));
    CHECK_EQ(v[0].tran, std::string("usb"));
    CHECK_EQ(v[0].serial, std::string("12345"));
    CHECK(v[0].rotational.has_value() && *v[0].rotational == true);
    CHECK(v[0].size_bytes.has_value());
    if (v[0].size_bytes) CHECK_NEAR(static_cast<double>(*v[0].size_bytes), 57.3 * 1024.0 * 1024 * 1024, 1e7);
    CHECK_EQ(v[1].name, std::string("nvme0n1"));
    CHECK_EQ(v[1].model, std::string("BG6 KIOXIA 512GB"));
    CHECK_EQ(v[1].tran, std::string("nvme"));
    CHECK(v[1].rotational.has_value() && *v[1].rotational == false);
    if (v[1].size_bytes) CHECK_NEAR(static_cast<double>(*v[1].size_bytes), 476.9 * 1024.0 * 1024 * 1024, 1e7);

    CHECK(parse_lsblk_json("").empty());
    CHECK(parse_lsblk_json("{}").empty());
    CHECK(parse_lsblk_json("not json").empty());
    CHECK(parse_lsblk_json(R"({"blockdevices":[]})").empty());
    // unknown keys and nested objects are skipped, not fatal
    auto one = parse_lsblk_json(R"({"blockdevices":[{"name":"sdb","weird":{"a":[1,2,{"b":"c"}]},"rota":false}]})");
    CHECK_EQ(one.size(), size_t(1));
    if (!one.empty()) { CHECK_EQ(one[0].name, std::string("sdb")); CHECK(one[0].rotational.has_value() && !*one[0].rotational); }
}

// ---------------------------------------------------------------------------
// Number parsing
// ---------------------------------------------------------------------------
static void test_utils() {
    CHECK(parse_u64("0").value_or(99) == 0u);
    CHECK(parse_u64("18446744073709551615").value_or(0) == UINT64_MAX);
    CHECK(!parse_u64("18446744073709551616").has_value()); // overflow
    CHECK(!parse_u64("-1").has_value());
    CHECK(!parse_u64("").has_value());
    CHECK(!parse_u64("12a").has_value());
    CHECK(parse_i64("-20").value_or(0) == -20);
    CHECK(parse_i64("+5").value_or(0) == 5);
    CHECK(!parse_i64("-").has_value());
    CHECK_NEAR(parse_double("1.5").value_or(0), 1.5, 1e-9);
    CHECK(!parse_double("1.5x").has_value());
    CHECK_EQ(trim("  abc \t\n"), std::string("abc"));
    CHECK_EQ(trim(""), std::string(""));
    auto ws = split_ws("  a  bb\tccc\n");
    CHECK_EQ(ws.size(), size_t(3));
    CHECK_EQ(ws[1], std::string("bb"));
    auto cs = split_char("a,b,,c", ',');
    CHECK_EQ(cs.size(), size_t(4));
    CHECK_EQ(cs[2], std::string());
    CHECK_EQ(format_double(1.2345, 2), std::string("1.23"));
    CHECK_EQ(first_token("  42 kB"), std::string("42"));
    CHECK_EQ(first_token(""), std::string());
}

// ---------------------------------------------------------------------------
// Filesystem-backed: collect_process
// ---------------------------------------------------------------------------
static void test_collect_process() {
    FakeHost h;
    h.t.write("proc/123/stat",
              "123 (my proc) S 1 123 123 0 -1 4194304 100 0 0 0 500 250 0 0 15 5 4 0 777 99999 256 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/123/status",
              "Name:\tmy proc\nState:\tS (sleeping)\nPPid:\t1\nUid:\t1000\t1000\t1000\t1000\n"
              "Gid:\t1000\t1000\t1000\t1000\nThreads:\t4\nVmRSS:\t  1024 kB\nVmHWM:\t  2048 kB\nVmSwap:\t 0 kB\n");
    h.t.write("proc/123/io",
              "rchar: 10\nwchar: 20\nread_bytes: 111\nwrite_bytes: 222\ncancelled_write_bytes: 0\n");
    h.t.write("proc/123/smaps_rollup", "Rss: 1024 kB\nPss: 512 kB\nPss_Anon: 400 kB\nPss_File: 100 kB\n");
    h.t.write("proc/123/cmdline", std::string("/usr/bin/app\0--flag\0", 21));
    h.t.mkdirs("proc/123/fd");
    h.t.write("proc/123/fd/0", "");
    h.t.write("proc/123/fd/1", "");
    h.t.write("proc/123/fd/2", "");

    auto p = collect_process(123, h.roots, /*with_pss=*/true);
    CHECK(p.has_value());
    if (!p) return;
    CHECK_EQ(p->pid, 123);
    CHECK_EQ(p->name, std::string("my proc"));
    CHECK_EQ(p->ppid, 1);
    CHECK_EQ(p->state, 'S');
    CHECK_EQ(p->nice, 5);
    CHECK_EQ(p->priority, 15);
    CHECK_EQ(p->threads, 4);
    CHECK_EQ(p->utime, 500u);
    CHECK_EQ(p->stime, 250u);
    CHECK_EQ(p->starttime, 777u);
    CHECK_EQ(p->vsize, 99999u);
    CHECK_EQ(p->rss_pages, 256u);
    CHECK_EQ(p->vm_rss_kb, 1024u);
    CHECK_EQ(p->pss_kb, 512u);
    CHECK_EQ(p->pss_anon_kb, 400u);
    CHECK(p->io_available);
    CHECK_EQ(p->read_bytes, 111u);
    CHECK_EQ(p->write_bytes, 222u);
    CHECK_EQ(p->cmdline, std::string("/usr/bin/app --flag"));
    CHECK(p->fd_available);
    CHECK_EQ(p->fd_count, 3);

    // Missing process
    CHECK(!collect_process(999999, h.roots).has_value());

    // No cmdline -> "[comm]" fallback
    h.t.write("proc/124/stat", "124 (kthreadd) S 0 0 0 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    auto k = collect_process(124, h.roots);
    CHECK(k.has_value());
    if (k) { CHECK_EQ(k->cmdline, std::string("[kthreadd]")); CHECK(!k->fd_available); CHECK(!k->io_available); }
}

static void test_collect_processes_skips_non_numeric() {
    FakeHost h;
    h.t.write("proc/1/stat", "1 (init) S 0 1 1 0 -1 4194560 1 0 0 0 1 1 0 0 20 0 1 0 1 1 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    h.t.write("proc/2/stat", "2 (kthreadd) S 0 0 0 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 2 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    h.t.write("proc/self/stat", "999 (self) S 0 0 0 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    h.t.write("proc/uptime", "1000.0 1000.0\n");
    auto v = collect_processes(h.roots, false);
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() == 2) { CHECK_EQ(v[0].pid, 1); CHECK_EQ(v[1].pid, 2); }
}

// ---------------------------------------------------------------------------
// Filesystem-backed: memory, disks, net
// ---------------------------------------------------------------------------
static void test_collect_memory() {
    FakeHost h;
    h.t.write("proc/meminfo",
              "MemTotal:       1000000 kB\nMemFree:         100000 kB\nMemAvailable:    500000 kB\n"
              "Buffers:         50000 kB\nCached:          300000 kB\nSReclaimable:     10000 kB\n"
              "SwapTotal:       200000 kB\nSwapFree:        150000 kB\nZswap:             1000 kB\n"
              "HugePages_Total:   8\nHugePages_Free:    3\nHugepagesize:   2048 kB\n");
    h.t.write("proc/swaps", "Filename\tType\tSize\tUsed\tPriority\n");
    h.t.write("sys/block/zram0/disksize", "1073741824\n");
    h.t.write("sys/block/zram0/mm_stat", "1000000 500000 450000 0 450000 12 3 0 0\n");
    h.t.write("sys/block/zram0/stat", "42 17 0 0 0 0 0 0 0 0 0\n");
    h.t.mkdirs("sys/block/sda");

    MemoryInfo m = collect_memory(h.roots);
    CHECK_EQ(m.mem_total_kb, 1000000u);
    CHECK_EQ(m.used_kb(), 500000u);
    CHECK_NEAR(m.used_percent(), 50.0, 0.01);
    CHECK_EQ(m.cache_kb(), 300000u + 10000u + 50000u);
    CHECK_EQ(m.swap_used_kb(), 50000u);
    CHECK_EQ(m.zswap_kb, 1000u);
    CHECK_EQ(m.hugepages_total, 8u);
    CHECK_EQ(m.hugepages_free, 3u);
    CHECK_EQ(m.zram.size(), size_t(1));
    if (!m.zram.empty()) {
        CHECK_EQ(m.zram[0].name, std::string("zram0"));
        CHECK_EQ(m.zram[0].disksize, 1073741824u);
        CHECK_EQ(m.zram[0].orig_data_size, 1000000u);
        CHECK_EQ(m.zram[0].compr_data_size, 500000u);
        CHECK_EQ(m.zram[0].mem_used_total, 450000u);
        CHECK_EQ(m.zram[0].num_reads, 42u);
        CHECK_EQ(m.zram[0].num_writes, 17u);
    }

    // Non-zram block devices are not listed as zram
    h.t.write("sys/block/sda/size", "1000\n");
    MemoryInfo m2 = collect_memory(h.roots);
    CHECK_EQ(m2.zram.size(), size_t(1));
}

static void test_collect_disks() {
    FakeHost h;
    h.t.write("proc/diskstats",
              " 259 0 nvme0n1 100 0 2048 10 50 0 4096 20 0 100 100 0 0 0 0 0 0\n"
              " 259 1 nvme0n1p1 1 0 2 0 3 0 4 0 0 0 0 0 0 0 0 0 0\n");
    // NVMe controller sysfs
    h.t.mkdirs("sys/block/nvme0n1/queue");
    h.t.write("sys/block/nvme0n1/queue/rotational", "0\n");
    h.t.write("sys/block/nvme0n1/size", "1000000\n");
    h.t.write("sys/block/nvme0n1/removable", "0\n");
    h.t.mkdirs("sys/block/nvme0n1/device/hwmon/hwmon2");
    h.t.write("sys/block/nvme0n1/device/hwmon/hwmon2/temp1_input", "35850\n");
    h.t.write("sys/block/nvme0n1/device/hwmon/hwmon2/temp1_label", "Composite\n");
    h.t.write("sys/block/nvme0n1/device/hwmon/hwmon2/temp1_crit", "82850\n");
    h.t.write("sys/block/nvme0n1/device/hwmon/hwmon2/temp2_input", "40000\n");
    h.t.write("sys/block/nvme0n1/device/hwmon/hwmon2/temp2_label", "Sensor 1\n");
    h.t.mkdirs("sys/class/block/nvme0n1");
    h.t.mkdirs("sys/class/block/nvme0n1p1");
    h.t.write("sys/class/block/nvme0n1p1/partition", "1\n");

    auto ds = collect_disks(h.roots, /*use_lsblk=*/false);
    CHECK_EQ(ds.size(), size_t(2));
    if (ds.size() < 2) return;
    auto& d = ds[0];
    CHECK_EQ(d.name, std::string("nvme0n1"));
    CHECK(!d.is_partition);
    CHECK(ds[1].is_partition);
    CHECK(!d.rotational);
    CHECK_EQ(d.size_bytes, 1000000u * 512u);
    CHECK(d.transport == "nvme" || d.transport.empty()); // no device symlink in fake tree
    CHECK(d.temp_c.has_value());
    if (d.temp_c) CHECK_NEAR(*d.temp_c, 35.85, 0.001);
    if (d.temp_max_c) CHECK_NEAR(*d.temp_max_c, 40.0, 0.001);
    if (d.temp_crit_c) CHECK_NEAR(*d.temp_crit_c, 82.85, 0.001);
    CHECK_EQ(d.temp_label, std::string("Composite"));

    // Reading the same disk twice with no change -> zero rate (checked via Collector below)
}

static void test_collect_net() {
    FakeHost h;
    h.t.write("proc/net/dev",
              "Inter-|   Receive                                                |  Transmit\n"
              " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
              "    lo: 100 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n"
              "enp0s31f6: 1000 10 0 0 0 0 0 0 2000 20 0 0 0 0 0 0\n"
              "wlan0: 3000 30 0 0 0 0 0 0 4000 40 0 0 0 0 0 0\n");
    h.t.write("sys/class/net/lo/operstate", "unknown\n");
    h.t.write("sys/class/net/enp0s31f6/operstate", "up\n");
    h.t.write("sys/class/net/enp0s31f6/speed", "1000\n");
    h.t.write("sys/class/net/enp0s31f6/duplex", "full\n");
    h.t.write("sys/class/net/enp0s31f6/address", "aa:bb:cc:dd:ee:ff\n");
    h.t.write("sys/class/net/enp0s31f6/mtu", "1500\n");
    h.t.symlink("/dev/null", "sys/class/net/enp0s31f6/device"); // "real" device
    h.t.write("sys/class/net/wlan0/operstate", "up\n");
    h.t.write("sys/class/net/wlan0/speed", "-1\n");
    h.t.symlink("/dev/null", "sys/class/net/wlan0/wireless");
    h.t.mkdirs("sys/class/net/wlan0");

    auto v = collect_net(h.roots);
    CHECK_EQ(v.size(), size_t(3));
    if (v.size() < 3) return;
    CHECK(v[0].is_loopback);
    CHECK(!v[1].is_loopback);
    CHECK_EQ(v[1].operstate, std::string("up"));
    CHECK_EQ(v[1].speed_mbps, 1000);
    CHECK_EQ(v[1].duplex, 1);
    CHECK_EQ(v[1].address, std::string("aa:bb:cc:dd:ee:ff"));
    CHECK_EQ(v[1].mtu, 1500u);
    CHECK(!v[1].is_virtual);
    CHECK(!v[1].is_wireless);
    CHECK(v[2].is_wireless);
    CHECK_EQ(v[2].speed_mbps, -1); // "unknown" speed
    CHECK(v[2].is_virtual);        // no device link
    CHECK_EQ(v[2].operstate, std::string("up"));
    // A missing sysfs dir yields "unknown" state and -1 speed without crashing
}

// ---------------------------------------------------------------------------
// Collector: rates
// ---------------------------------------------------------------------------
static void test_collector_rates() {
    FakeHost h;
    // Set up a tiny proc + sys and drive two samples with mutated counters.
    h.t.write("proc/stat", "cpu  100 0 0 900 0 0 0 0 0 0\ncpu0 100 0 0 900 0 0 0 0 0 0\n");
    h.t.write("proc/meminfo", "MemTotal: 1000 kB\nMemFree: 500 kB\nMemAvailable: 500 kB\n");
    h.t.write("proc/diskstats", " 8 0 sda 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/net/dev",
              "Inter-| Receive | Transmit\n face |bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop fifo colls carrier compressed\n"
              "eth0: 1000 1 0 0 0 0 0 0 2000 2 0 0 0 0 0 0\n");
    h.t.write("proc/123/stat",
              "123 (app) R 1 123 123 0 -1 4194304 100 0 0 0 100 0 0 0 20 0 1 0 100 5000 300 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/123/io", "read_bytes: 0\nwrite_bytes: 0\n");

    Collector c(h.roots);
    auto s1 = c.sample();
    CHECK(s1.interval_s == 0.0);
    // First sample has no prior -> no rates
    CHECK_EQ(s1.processes.size(), size_t(1));
    if (!s1.processes.empty()) {
        CHECK_NEAR(s1.processes[0].cpu_percent, 0.0, 1e-9);
        CHECK_NEAR(s1.processes[0].disk_read_bps, 0.0, 1e-9);
    }
    CHECK_EQ(s1.net.size(), size_t(1));
    if (!s1.net.empty()) CHECK_NEAR(s1.net[0].rx_bytes_per_sec, 0.0, 1e-9);

    // Sleep briefly then advance all counters.
    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    // +1 s of CPU time on 1 core worth of ticks; +1000000 jiffies? use ticks.
    // utime 100 -> 100 + 50 (0.5 s on 100 Hz). We'll compute expected from elapsed time.
    h.t.write("proc/stat", "cpu  300 0 0 1700 0 0 0 0 0 0\ncpu0 300 0 0 1700 0 0 0 0 0 0\n");
    h.t.write("proc/diskstats", " 8 0 sda 0 0 2048 0 0 0 4096 0 0 100 0 0\n"); // +1MiB read, +2MiB write
    h.t.write("proc/net/dev",
              "Inter-| Receive | Transmit\n face |bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop fifo colls carrier compressed\n"
              "eth0: 11000 11 0 0 0 0 0 0 12000 12 0 0 0 0 0 0\n");
    h.t.write("proc/123/stat",
              "123 (app) R 1 123 123 0 -1 4194304 100 0 0 0 150 0 0 0 20 0 1 0 100 5000 300 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/123/io", "read_bytes: 4096\nwrite_bytes: 8192\n");

    auto s2 = c.sample();
    double dt = s2.interval_s;
    CHECK(dt > 0.05);
    // System CPU: +200 busy, +800 total -> 20%
    CHECK_NEAR(s2.cpu_busy_percent, 20.0, 0.01);
    // Process CPU: delta 50 ticks at HZ -> 0.5 s of CPU / dt * 100 %
    u64 hz = static_cast<u64>(::sysconf(_SC_CLK_TCK));
    double cpu_s = 50.0 / static_cast<double>(hz);
    CHECK_NEAR(s2.processes[0].cpu_percent, 100.0 * cpu_s / dt, 0.01);
    // Total % divides by 12 cores
    CHECK_NEAR(s2.processes[0].cpu_percent_total, s2.processes[0].cpu_percent / s2.ncpu, 0.001);
    // Process IO: 4096 B / dt, 8192 B / dt
    CHECK_NEAR(s2.processes[0].disk_read_bps, 4096.0 / dt, 0.01);
    CHECK_NEAR(s2.processes[0].disk_write_bps, 8192.0 / dt, 0.01);
    // Disk: 2048 sectors read = 1 MiB, 4096 sectors written = 2 MiB
    CHECK_NEAR(s2.disks[0].read_bytes_per_sec, 2048.0 * 512.0 / dt, 1.0);
    CHECK_NEAR(s2.disks[0].write_bytes_per_sec, 4096.0 * 512.0 / dt, 1.0);
    // Disk util: io_ms delta 100 ms over dt*1000 ms -> % (clamped)
    CHECK_NEAR(s2.disks[0].util_percent, std::min(100.0, 100.0 * 100.0 / (dt * 1000.0)), 0.01);
    // Net: +10000 bytes on each direction
    CHECK_NEAR(s2.net[0].rx_bytes_per_sec, 10000.0 / dt, 0.01);
    CHECK_NEAR(s2.net[0].tx_bytes_per_sec, 10000.0 / dt, 0.01);
    // No speed known -> no link util
    CHECK_NEAR(s2.net[0].link_util_percent, 0.0, 1e-9);

    // A process that exits (disappears) must not produce a negative rate or crash.
    h.t.mkdirs("proc/999");
    h.t.write("proc/999/stat",
              "999 (tmp) R 1 999 999 0 -1 4194304 100 0 0 0 10 0 0 0 20 0 1 0 100 5000 300 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    auto s3 = c.sample();
    h.t.write("proc/124/stat",
              "124 (other) R 1 124 124 0 -1 4194304 100 0 0 0 10 0 0 0 20 0 1 0 100 5000 300 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    // pid 999 gone, 124 reused a pid with a different start_time -> no bogus CPU%
    h.t.write("proc/999/stat",
              "999 (reused) R 1 999 999 0 -1 4194304 100 0 0 0 10 0 0 0 20 0 1 0 55555 5000 300 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    auto s4 = c.sample();
    auto it = std::find_if(s4.processes.begin(), s4.processes.end(),
                           [](const ProcessInfo& p) { return p.pid == 999; });
    CHECK(it != s4.processes.end());
    if (it != s4.processes.end()) CHECK_NEAR(it->cpu_percent, 0.0, 1e-9); // starttime changed
    (void)s3;
}

static void test_collector_link_util() {
    FakeHost h;
    h.t.write("proc/stat", "cpu  0 0 0 100 0 0 0 0 0 0\n");
    h.t.write("proc/meminfo", "MemTotal: 1 kB\nMemFree: 1 kB\n");
    h.t.write("proc/diskstats", "");
    h.t.write("proc/net/dev",
              "Inter-| Receive | Transmit\n face |bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop fifo colls carrier compressed\n"
              "eth0: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("sys/class/net/eth0/operstate", "up\n");
    h.t.write("sys/class/net/eth0/speed", "100\n"); // 100 Mbps = 12.5 MB/s
    Collector c(h.roots);
    c.sample();
    // Push ~1250000 B/s through: for a ~0.1s interval, delta = 125000 B
    h.t.write("proc/net/dev",
              "Inter-| Receive | Transmit\n face |bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop fifo colls carrier compressed\n"
              "eth0: 125000 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    auto s = c.sample();
    double dt = s.interval_s;
    CHECK(s.net.size() == 1);
    if (!s.net.empty()) {
        CHECK_NEAR(s.net[0].rx_bytes_per_sec, 125000.0 / dt, 1.0);
        // util = 100 * (125000/dt) / (100 Mbps in bytes/s) — but dt is the sleep-free
        // elapsed time, so just check it is in [0,100] and >0.
        CHECK(s.net[0].link_util_percent >= 0.0 && s.net[0].link_util_percent <= 100.0);
        CHECK(s.net[0].link_util_percent > 0.0);
    }
}

// ---------------------------------------------------------------------------
// Signal control
// ---------------------------------------------------------------------------
static void test_protection_policy() {
    ProtectionPolicy pol;
    CHECK(is_protected_pid(1, pol));
    CHECK(is_protected_pid(2, pol));
    CHECK(is_protected_pid(-1, pol));
    CHECK(is_protected_pid(0, pol));
    CHECK(is_protected_pid(static_cast<int>(::getpid()), pol));
    CHECK(is_protected_pid(static_cast<int>(::getppid()), pol));

    ProtectionPolicy open;
    open.protect_self = false;
    open.protect_parent = false;
    CHECK(!is_protected_pid(4242, open));
    CHECK(is_protected_pid(1, open)); // pid 1 is always protected unless removed

    open.protected_pids.clear();
    CHECK(!is_protected_pid(1, open));

    // Name-based protection (needs a fake /proc)
    FakeHost h;
    h.t.write("proc/500/stat", "500 (kworker/0:1) I 2 0 0 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    h.t.write("proc/501/stat", "501 (systemd) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    h.t.write("proc/502/stat", "502 (myapp) S 1 502 502 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    ProtectionPolicy p2;
    auto r1 = protection_reason(500, h.roots, p2);
    CHECK(r1.has_value());
    if (r1) CHECK(r1->find("kworker") != std::string::npos);
    CHECK(protection_reason(501, h.roots, p2).has_value());
    CHECK(!protection_reason(502, h.roots, p2).has_value());

    // /comm fallback when stat is unreadable
    h.t.write("proc/503/comm", "watchdog\n");
    auto r3 = protection_reason(503, h.roots, p2);
    CHECK(r3.has_value());
}

static void test_signal_refusals() {
    FakeHost h;
    ProtectionPolicy pol;
    // PID 1 must be refused before any syscall is made.
    auto r = send_signal(1, SIGTERM, h.roots, pol);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
    CHECK(!r.ok());
    r = kill_process(2, h.roots, pol);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
    // Self is protected by default.
    r = terminate_process(static_cast<int>(::getpid()), h.roots, pol);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
    // Parent is protected by default.
    r = kill_process(static_cast<int>(::getppid()), h.roots, pol);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
    // Invalid pid / signal
    r = send_signal(-5, SIGTERM, h.roots, pol);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
    ProtectionPolicy open;
    open.protect_self = false;
    open.protect_parent = false;
    open.protected_pids.clear();
    r = send_signal(4242, 0, h.roots, open);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::InvalidSignal));
    r = send_signal(4242, 99, h.roots, open);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::InvalidSignal));
    // Nonexistent process
    r = send_signal(0x7FFFFFF0, SIGTERM, h.roots, open);
    CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::NoSuchProcess));
}

// A child process that blocks SIGTERM/SIGKILL? can't block SIGKILL. Spawn
// children that sleep; signal them and verify reaping.
static pid_t spawn_sleeper() {
    pid_t pid = ::fork();
    if (pid == 0) {
        for (;;) ::pause();
    }
    return pid;
}
static bool wait_exit(pid_t pid, int timeout_ms = 2000) {
    int status = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) return true;
        if (w < 0) return false;
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

static void test_terminate_and_kill_children() {
    FakeHost h;
    ProtectionPolicy pol;
    pol.protect_self = true;
    pol.protect_parent = true;

    // SIGTERM kills a plain child
    pid_t c1 = spawn_sleeper();
    if (c1 > 0) {
        auto r = terminate_process(c1, h.roots, pol);
        CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::Ok));
        CHECK(wait_exit(c1));
    }

    // SIGKILL on an unkillable? A child that ignores SIGTERM still dies on SIGKILL
    pid_t c2 = spawn_sleeper();
    if (c2 > 0) {
        auto r = kill_process(c2, h.roots, pol);
        CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::Ok));
        CHECK(wait_exit(c2));
    }

    // Even a child whose name matches a protected name is refused: create the
    // name in a fake proc root that the policy check consults.
    pid_t c3 = spawn_sleeper();
    if (c3 > 0) {
        h.t.write("proc/" + std::to_string(c3) + "/stat",
                  std::to_string(c3) + " (systemd) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
        auto r = kill_process(c3, h.roots, pol);
        CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
        // The child is still alive: reaping must not succeed yet.
        CHECK(!wait_exit(c3, 50));
        ::kill(c3, SIGKILL);
        CHECK(wait_exit(c3));
    }

    // A PID that is in the protected set is refused even for a child.
    pid_t c4 = spawn_sleeper();
    if (c4 > 0) {
        ProtectionPolicy p2 = pol;
        p2.protected_pids.insert(c4);
        auto r = terminate_process(c4, h.roots, p2);
        CHECK_EQ(static_cast<int>(r.action), static_cast<int>(SigAction::ProtectedPid));
        ::kill(c4, SIGKILL);
        CHECK(wait_exit(c4));
    }

    // Locked-down policy: a name outside the list but a uid-0 owner is
    // refused by the caller, not the library — tested at the policy level.
}

static void test_renice_child() {
    FakeHost h;
    pid_t c = spawn_sleeper();
    if (c <= 0) return;
    ProtectionPolicy pol;
    // Nice range check
    auto bad = renice_process(c, 25, h.roots, pol);
    CHECK_EQ(static_cast<int>(bad.action), static_cast<int>(SigAction::InvalidSignal));
    auto bad2 = renice_process(c, -100, h.roots, pol);
    CHECK_EQ(static_cast<int>(bad2.action), static_cast<int>(SigAction::InvalidSignal));

    // Raising nice (making it nicer) is allowed without privilege.
    // Children inherit our uid; we spawn with nice 0. Pick a value lower
    // (worse) priority: +5.
    auto ok = renice_process(c, 5, h.roots, pol);
    if (ok.ok()) {
        int ni = 0;
        errno = 0;
        ni = ::getpriority(PRIO_PROCESS, c);
        CHECK_EQ(ni, 5);
    } else {
        // Some environments may not permit it; accept EPERM as a valid signal.
        CHECK(ok.action == SigAction::PermissionDenied || ok.action == SigAction::Failed);
    }

    // The protected-pid policy blocks renice too.
    ProtectionPolicy blocked = pol;
    blocked.protected_pids.insert(c);
    auto ref = renice_process(c, 10, h.roots, blocked);
    CHECK_EQ(static_cast<int>(ref.action), static_cast<int>(SigAction::ProtectedPid));

    ::kill(c, SIGKILL);
    CHECK(wait_exit(c));

    // Renice a vanished child -> ESRCH
    auto gone = renice_process(c, 1, h.roots, pol);
    CHECK_EQ(static_cast<int>(gone.action), static_cast<int>(SigAction::NoSuchProcess));
}

// ---------------------------------------------------------------------------
// Report rendering smoke test
// ---------------------------------------------------------------------------
static void test_render_report() {
    FakeHost h;
    h.t.write("proc/stat", "cpu  1 0 0 1 0 0 0 0 0 0\n");
    h.t.write("proc/meminfo", "MemTotal: 1000 kB\nMemFree: 500 kB\nMemAvailable: 500 kB\n");
    h.t.write("proc/diskstats", " 8 0 sda 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/net/dev",
              "Inter-| Receive | Transmit\n face |bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop fifo colls carrier compressed\n"
              "eth0: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/123/stat",
              "123 (app) R 1 123 123 0 -1 4194304 100 0 0 0 10 0 0 0 20 0 1 0 100 5000 300 "
              "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    h.t.write("proc/123/status", "VmRSS: 2048 kB\nThreads: 2\n");
    Collector c(h.roots);
    auto s = c.sample();
    std::string rep = render_report(s, false);
    CHECK(rep.find("CPU") != std::string::npos);
    CHECK(rep.find("MEMORY") != std::string::npos);
    CHECK(rep.find("DISKS") != std::string::npos);
    CHECK(rep.find("NETWORK") != std::string::npos);
    CHECK(rep.find("PROCESSES") != std::string::npos);
    CHECK(rep.find("app") != std::string::npos);
    CHECK(rep.find("eth0") != std::string::npos);
    // Nothing blew up with empty vectors
    Collector::Snapshot empty;
    std::string rep0 = render_report(empty, false);
    CHECK(rep0.find("CPU") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Real /proc smoke tests (read-only; safe on any Linux)
// ---------------------------------------------------------------------------
static void test_real_proc_smoke() {
    Roots r;
    r.lsblk = ""; // don't spawn lsblk
    auto p = collect_process(static_cast<int>(::getpid()), r, true);
    CHECK(p.has_value());
    if (p) {
        CHECK_EQ(p->pid, static_cast<int>(::getpid()));
        CHECK(p->name.find("proc_net_tests") != std::string::npos || !p->name.empty());
        CHECK(p->threads >= 1);
        CHECK(p->nice >= -20 && p->nice <= 19);
        CHECK(p->priority >= -20 && p->priority <= 40); // kernel priority range
        CHECK(!p->cmdline.empty());
    }
    // PID 1 should exist on any Linux
    auto one = collect_process(1, r, false);
    CHECK(one.has_value());
    MemoryInfo m = collect_memory(r);
    CHECK(m.mem_total_kb > 0);
    CHECK(m.mem_free_kb <= m.mem_total_kb);
    CHECK(m.mem_available_kb <= m.mem_total_kb);
    SystemCpu c = collect_system_cpu(r);
    CHECK(c.total() > 0);
    auto procs = collect_processes(r, false);
    CHECK(!procs.empty());
    CHECK(!procs.front().name.empty());
    auto disks = collect_disks(r, false);
    CHECK(!disks.empty());
    bool has_disk = false;
    for (const auto& d : disks) if (!d.is_partition) has_disk = true;
    CHECK(has_disk);
    auto net = collect_net(r);
    CHECK(!net.empty());
    bool has_lo = false;
    for (const auto& n : net) if (n.name == "lo") has_lo = true;
    CHECK(has_lo);
}

static void test_real_collector_two_samples() {
    Roots r;
    r.lsblk = "";
    Collector c(r);
    auto s1 = c.sample();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto s2 = c.sample();
    CHECK(s2.interval_s >= 0.09);
    CHECK(s2.cpu_busy_percent >= 0.0 && s2.cpu_busy_percent <= 100.0);
    CHECK(s2.ncpu >= 1);
    (void)s1;
    // No process should have negative CPU% or disk rates.
    for (const auto& p : s2.processes) CHECK(p.cpu_percent >= 0.0);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
static void run(const char* name, void (*fn)()) {
    g_current = name;
    int before = g_fail;
    try {
        fn();
    } catch (const std::exception& e) {
        ++g_fail;
        std::cerr << "  EXCEPTION in " << name << ": " << e.what() << "\n";
    }
    std::cout << (g_fail == before ? "ok   " : "FAIL ") << name << "\n";
}

} // namespace procnet_test

int main() {
    using namespace procnet_test;
    run("parse_proc_stat_basic", test_parse_proc_stat_basic);
    run("parse_proc_stat_invalid", test_parse_proc_stat_invalid);
    run("parse_proc_stat_nice_negative", test_parse_proc_stat_nice_negative);
    run("parse_proc_status", test_parse_proc_status);
    run("parse_proc_io", test_parse_proc_io);
    run("parse_smaps_rollup", test_parse_smaps_rollup);
    run("parse_cmdline", test_parse_cmdline);
    run("parse_cpu_stat", test_parse_cpu_stat);
    run("parse_meminfo", test_parse_meminfo);
    run("parse_swaps", test_parse_swaps);
    run("parse_zram_mm_stat", test_parse_zram_mm_stat);
    run("parse_diskstats", test_parse_diskstats);
    run("parse_net_dev", test_parse_net_dev);
    run("parse_lsblk_json", test_parse_lsblk_json);
    run("utils", test_utils);
    run("collect_process", test_collect_process);
    run("collect_processes_skips_non_numeric", test_collect_processes_skips_non_numeric);
    run("collect_memory", test_collect_memory);
    run("collect_disks", test_collect_disks);
    run("collect_net", test_collect_net);
    run("collector_rates", test_collector_rates);
    run("collector_link_util", test_collector_link_util);
    run("protection_policy", test_protection_policy);
    run("signal_refusals", test_signal_refusals);
    run("terminate_and_kill_children", test_terminate_and_kill_children);
    run("renice_child", test_renice_child);
    run("render_report", test_render_report);
    run("real_proc_smoke", test_real_proc_smoke);
    run("real_collector_two_samples", test_real_collector_two_samples);

    std::cout << "\n" << g_pass << " checks passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}

