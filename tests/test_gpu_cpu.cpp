// Unit tests for the lswtm hardware telemetry collector.
//
// Tests come in two flavours:
//   * fixture tests — build a fake /proc + /sys tree in a temp directory and
//     point gpu_cpu::Config at it, so every parser is exercised without
//     depending on the host's hardware.
//   * host tests — smoke-test the live machine and skip when a resource is
//     unavailable (e.g. no GPU exposed to the sandbox).

#include "collectors/gpu_cpu.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// Fixture tree helper
// ---------------------------------------------------------------------------

class TempTree {
public:
    TempTree() {
        std::string tmpl = (fs::temp_directory_path() / "lswtm-test-XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* dir = ::mkdtemp(buf.data());
        EXPECT_NE(dir, nullptr);
        root_ = dir ? dir : "";
    }

    ~TempTree() {
        std::error_code ec;
        if (!root_.empty()) fs::remove_all(root_, ec);
    }

    TempTree(const TempTree&) = delete;
    TempTree& operator=(const TempTree&) = delete;

    const fs::path& root() const { return root_; }

    // Writes `content` to `<root>/<rel>` creating parents as needed.
    void write(const std::string& rel, const std::string& content) const {
        fs::path p = root_ / rel;
        fs::create_directories(p.parent_path());
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "cannot write " << p;
        out << content;
    }

    void symlink(const std::string& target, const std::string& link_rel) const {
        fs::path p = root_ / link_rel;
        std::error_code ec;
        // Parent directories are created without following existing symlinks.
        for (fs::path q = p.parent_path(); !q.empty(); q = q.parent_path()) {
            if (fs::is_directory(q) || fs::is_symlink(q)) break;
            fs::create_directories(q, ec);
            if (q == root_) break;
        }
        fs::create_symlink(target, p, ec);
    }

    void mkdir(const std::string& rel) const { fs::create_directories(root_ / rel); }

    gpu_cpu::Config config() const {
        gpu_cpu::Config c;
        c.proc_root = (root_ / "proc").string();
        c.sys_root = (root_ / "sys").string();
        c.lspci_path = "";           // never shell out during tests
        c.intel_gpu_top_path = "";   // idem
        c.pci_ids_paths = {(root_ / "pci.ids").string()};
        return c;
    }

private:
    fs::path root_;
};

// A minimal but internally consistent /proc/cpuinfo + /proc/stat + sysfs CPU.
void write_standard_cpu(const TempTree& t) {
    t.write("proc/cpuinfo",
            "processor\t: 0\n"
            "vendor_id\t: GenuineIntel\n"
            "cpu family\t: 6\n"
            "model\t\t: 154\n"
            "model name\t: Intel(R) Core(TM) i7-12700K\n"
            "stepping\t: 2\n"
            "microcode\t: 0x24\n"
            "cache size\t: 12288 KB\n"
            "physical id\t: 0\n"
            "siblings\t: 4\n"
            "core id\t\t: 0\n"
            "cpu cores\t: 2\n"
            "flags\t\t: fpu vme de pse tsc msr pae sse sse2\n"
            "bogomips\t: 4992.00\n"
            "clflush size\t: 64\n"
            "cache_alignment\t: 64\n"
            "\n"
            "processor\t: 1\n"
            "vendor_id\t: GenuineIntel\n"
            "cpu family\t: 6\n"
            "model\t\t: 154\n"
            "model name\t: Intel(R) Core(TM) i7-12700K\n"
            "stepping\t: 2\n"
            "microcode\t: 0x24\n"
            "cache size\t: 12288 KB\n"
            "physical id\t: 0\n"
            "siblings\t: 4\n"
            "core id\t\t: 0\n"
            "cpu cores\t: 2\n"
            "\n");

    t.write("proc/stat",
            "cpu  100 0 50 800 10 0 5 0 0 0\n"
            "cpu0 50 0 25 400 5 0 3 0 0 0\n"
            "cpu1 50 0 25 400 5 0 2 0 0 0\n"
            "intr 0\n"
            "ctxt 123\n"
            "btime 1700000000\n");

    // sysfs cpu0 cache
    t.write("sys/devices/system/cpu/cpu0/cache/index0/level", "1\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index0/type", "Data\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index0/size", "48K\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index0/shared_cpu_list", "0-1\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index0/ways_of_associativity", "12\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index0/number_of_sets", "64\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index0/coherency_line_size", "64\n");

    t.write("sys/devices/system/cpu/cpu0/cache/index2/level", "2\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index2/type", "Unified\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index2/size", "1280K\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index2/shared_cpu_list", "0-1\n");

    t.write("sys/devices/system/cpu/cpu0/cache/index3/level", "3\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index3/type", "Unified\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index3/size", "12288K\n");
    t.write("sys/devices/system/cpu/cpu0/cache/index3/shared_cpu_list", "0-3\n");

    // topology + cpufreq, exposed through the cpufreq policy as on
    // intel_pstate systems.
    t.write("sys/devices/system/cpu/cpu0/topology/core_id", "0\n");
    t.write("sys/devices/system/cpu/cpu0/topology/physical_package_id", "0\n");
    t.write("sys/devices/system/cpu/cpu0/topology/thread_siblings_list", "0-1\n");
    t.write("sys/devices/system/cpu/cpu1/topology/core_id", "0\n");
    t.write("sys/devices/system/cpu/cpu1/topology/physical_package_id", "0\n");
    t.write("sys/devices/system/cpu/cpu1/topology/thread_siblings_list", "0-1\n");

    t.write("sys/devices/system/cpu/cpufreq/policy0/affected_cpus", "0 1\n");
    t.write("sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq", "3600000\n");
    t.write("sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", "4900000\n");
    t.write("sys/devices/system/cpu/cpufreq/policy0/cpuinfo_min_freq", "800000\n");
    t.write("sys/devices/system/cpu/cpufreq/policy0/base_frequency", "3600000\n");
    t.write("sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "powersave\n");
    t.write("sys/devices/system/cpu/cpufreq/policy0/scaling_driver", "intel_pstate\n");

    t.write("sys/devices/system/cpu/online", "0-1\n");
    t.write("sys/devices/system/cpu/possible", "0-3\n");
    t.write("sys/devices/system/cpu/present", "0-1\n");
}

// A fake AMD card: card0 under /sys/class/drm, backed by a PCI device.
void write_amd_card(const TempTree& t) {
    const std::string pci = "sys/devices/pci0000:00/0000:03:00.0";
    t.write(pci + "/vendor", "0x1002\n");
    t.write(pci + "/device", "0x744c\n");
    t.write(pci + "/class", "0x030000\n");
    t.write(pci + "/revision", "0xc8\n");
    t.write(pci + "/current_link_speed", "16.0 GT/s PCIe\n");
    t.write(pci + "/current_link_width", "16\n");
    t.write(pci + "/max_link_speed", "32.0 GT/s PCIe\n");
    t.write(pci + "/max_link_width", "16\n");
    t.write(pci + "/gpu_busy_percent", "42\n");
    t.write(pci + "/mem_busy_percent", "7\n");
    t.write(pci + "/mem_info_vram_total", "17179869184\n");
    t.write(pci + "/mem_info_vram_used", "2147483648\n");
    t.write(pci + "/mem_info_gtt_total", "8589934592\n");
    t.write(pci + "/mem_info_gtt_used", "1073741824\n");
    t.write(pci + "/product_name", "AMD Radeon RX 7900 XTX\n");

    // hwmon with temperatures, fan and power.
    t.write(pci + "/hwmon/hwmon5/name", "amdgpu\n");
    t.write(pci + "/hwmon/hwmon5/temp1_label", "edge\n");
    t.write(pci + "/hwmon/hwmon5/temp1_input", "56000\n");
    t.write(pci + "/hwmon/hwmon5/temp2_label", "junction\n");
    t.write(pci + "/hwmon/hwmon5/temp2_input", "61000\n");
    t.write(pci + "/hwmon/hwmon5/temp3_label", "mem\n");
    t.write(pci + "/hwmon/hwmon5/temp3_input", "53000\n");
    t.write(pci + "/hwmon/hwmon5/fan1_input", "1450\n");
    t.write(pci + "/hwmon/hwmon5/power1_average", "120000000\n");

    // pp_dpm tables: the starred line is the current clock.
    t.write(pci + "/pp_dpm_sclk", "0: 500Mhz\n1: 2500Mhz *\n2: 3000Mhz\n");
    t.write(pci + "/pp_dpm_mclk", "0: 96Mhz\n1: 1250Mhz *\n");

    // PCI bus enumeration entry (sysfs exposes every device as a symlink).
    t.symlink("../../../devices/pci0000:00/0000:03:00.0", "sys/bus/pci/devices/0000:03:00.0");

    // DRM card directory, with a symlinked device directory.
    t.mkdir("sys/class/drm/card0");
    t.symlink("../../../devices/pci0000:00/0000:03:00.0", "sys/class/drm/card0/device");
    t.write("sys/class/drm/card0/uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\n");
    t.symlink("../../../bus/pci/drivers/amdgpu", "sys/devices/pci0000:00/0000:03:00.0/driver");
}

// A fake Intel integrated GPU.
void write_intel_card(const TempTree& t) {
    const std::string pci = "sys/devices/pci0000:00/0000:00:02.0";
    t.write(pci + "/vendor", "0x8086\n");
    t.write(pci + "/device", "0xa7a1\n");
    t.write(pci + "/class", "0x030000\n");
    t.write(pci + "/current_link_speed", "Unknown\n");
    t.write(pci + "/current_link_width", "0\n");
    t.write(pci + "/max_link_speed", "Unknown\n");
    t.write(pci + "/max_link_width", "255\n");

    t.write("sys/class/drm/card1/gt_cur_freq_mhz", "900\n");
    t.write("sys/class/drm/card1/gt_max_freq_mhz", "1250\n");
    t.write("sys/class/drm/card1/gt_act_freq_mhz", "950\n");
    t.write("sys/class/drm/card1/gt/gt0/rps_cur_freq_mhz", "300\n");

    t.write(pci + "/uevent", "DRIVER=i915\nPCI_ID=8086:A7A1\nPCI_SLOT_NAME=0000:00:02.0\n");
    t.symlink("../../../bus/pci/drivers/i915", "sys/devices/pci0000:00/0000:00:02.0/driver");
    t.symlink("../../../devices/pci0000:00/0000:00:02.0", "sys/bus/pci/devices/0000:00:02.0");
    t.mkdir("sys/class/drm/card1");
    t.symlink("../../../devices/pci0000:00/0000:00:02.0", "sys/class/drm/card1/device");
}

// A fake NVIDIA card; telemetry comes from NVML, which is unavailable in the
// test environment, so the PCI/sysfs path must still work.
void write_nvidia_card(const TempTree& t) {
    const std::string pci = "sys/devices/pci0000:00/0000:01:00.0";
    t.write(pci + "/vendor", "0x10de\n");
    t.write(pci + "/device", "0x2684\n");
    t.write(pci + "/class", "0x030000\n");
    t.write(pci + "/current_link_speed", "16.0 GT/s PCIe\n");
    t.write(pci + "/current_link_width", "16\n");
    t.write(pci + "/max_link_speed", "16.0 GT/s PCIe\n");
    t.write(pci + "/max_link_width", "16\n");
    t.symlink("../../../devices/pci0000:00/0000:01:00.0", "sys/bus/pci/devices/0000:01:00.0");
    t.mkdir("sys/class/drm/card2");
    t.symlink("../../../devices/pci0000:00/0000:01:00.0", "sys/class/drm/card2/device");
}

const std::string kMinimalPciIds =
    "# test database\n"
    "1002  Advanced Micro Devices, Inc. [AMD/ATI]\n"
    "\t744c  Navi 31 [Radeon RX 7900 XT/7900 XTX/7900GRE/7900M]\n"
    "10de  NVIDIA Corporation\n"
    "\t2684  AD102 [GeForce RTX 4090]\n"
    "8086  Intel Corporation\n"
    "\ta7a1  Raptor Lake-P [Iris Xe Graphics]\n";

} // namespace

// ===========================================================================
// CPU: parser tests
// ===========================================================================

TEST(CpuParsing, ReadsModelSteppingAndMicrocode) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    const auto& cpu = snap.cpu;

    EXPECT_EQ(cpu.model_name, "Intel(R) Core(TM) i7-12700K");
    EXPECT_EQ(cpu.vendor_id, "GenuineIntel");
    EXPECT_EQ(cpu.family, 6);
    EXPECT_EQ(cpu.model, 154);
    EXPECT_EQ(cpu.stepping, 2);
    EXPECT_EQ(cpu.microcode, "0x24");
    EXPECT_EQ(cpu.cache_size_text, "12288 KB");
}

TEST(CpuParsing, ReadsFlagList) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_FALSE(snap.cpu.cpus.empty());
    const auto& flags = snap.cpu.cpus[0].flags;
    EXPECT_NE(std::find(flags.begin(), flags.end(), "sse2"), flags.end());
    EXPECT_NE(std::find(flags.begin(), flags.end(), "fpu"), flags.end());
}

TEST(CpuParsing, SplitsProcessorBlocks) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.cpu.cpus.size(), 2u);
    EXPECT_EQ(snap.cpu.cpus[0].index, 0);
    EXPECT_EQ(snap.cpu.cpus[1].index, 1);
    EXPECT_EQ(snap.cpu.cpus[0].model_name, snap.cpu.cpus[1].model_name);
}

TEST(CpuParsing, ReadsCacheGeometryFromSysfs) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.cpu.caches.size(), 3u);

    const auto& l1 = snap.cpu.caches[0];
    EXPECT_EQ(l1.level, 1);
    EXPECT_EQ(l1.type, "Data");
    ASSERT_TRUE(l1.size_bytes.has_value());
    EXPECT_EQ(*l1.size_bytes, 48u * 1024u);
    EXPECT_EQ(l1.shared_cpu_list, "0-1");
    ASSERT_TRUE(l1.ways_of_associativity.has_value());
    EXPECT_EQ(*l1.ways_of_associativity, 12);

    const auto& l3 = snap.cpu.caches[2];
    EXPECT_EQ(l3.level, 3);
    EXPECT_EQ(l3.type, "Unified");
    ASSERT_TRUE(l3.size_bytes.has_value());
    EXPECT_EQ(*l3.size_bytes, 12288u * 1024u);
}

TEST(CpuParsing, FallsBackToCpuinfoCacheSizeWhenSysfsIsEmpty) {
    TempTree t;
    t.write("proc/cpuinfo",
            "processor\t: 0\n"
            "model name\t: Test CPU\n"
            "cache size\t: 4096 KB\n"
            "\n");
    t.write("proc/stat", "cpu  1 0 1 10 0 0 0 0 0 0\n");
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.cpu.caches.size(), 1u);
    EXPECT_EQ(snap.cpu.caches[0].level, 3);
    ASSERT_TRUE(snap.cpu.caches[0].size_bytes.has_value());
    EXPECT_EQ(*snap.cpu.caches[0].size_bytes, 4096u * 1024u);
}

TEST(CpuParsing, ReadsPerCoreFrequencyFromPolicy) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    // Both CPUs are covered by policy0 (affected_cpus "0 1").
    for (const auto& c : snap.cpu.cpus) {
        ASSERT_TRUE(c.freq_khz.has_value()) << "cpu " << c.index;
        EXPECT_EQ(*c.freq_khz, 3600000);
        ASSERT_TRUE(c.freq_max_khz.has_value());
        EXPECT_EQ(*c.freq_max_khz, 4900000);
        ASSERT_TRUE(c.freq_min_khz.has_value());
        EXPECT_EQ(*c.freq_min_khz, 800000);
        ASSERT_TRUE(c.freq_base_khz.has_value());
        EXPECT_EQ(*c.freq_base_khz, 3600000);
        EXPECT_EQ(c.governor, "powersave");
        EXPECT_EQ(c.scaling_driver, "intel_pstate");
    }
}

TEST(CpuParsing, ReadsTopologyAndCountsPhysicalCores) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    EXPECT_EQ(snap.cpu.logical_count, 2);
    // Both logical CPUs are thread 0/1 of physical core 0.
    EXPECT_EQ(snap.cpu.physical_cores, 1);
    EXPECT_TRUE(snap.cpu.smt_enabled);
    EXPECT_EQ(snap.cpu.package_count, 1);
    ASSERT_EQ(snap.cpu.cpus[0].thread_siblings.size(), 2u);
    EXPECT_EQ(snap.cpu.cpus[0].thread_siblings[0], 0);
    EXPECT_EQ(snap.cpu.cpus[0].thread_siblings[1], 1);
}

TEST(CpuParsing, ReadsOnlineAndPossibleMasks) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    EXPECT_EQ(snap.cpu.online_count, 2);
    EXPECT_EQ(snap.cpu.online_cpus, (std::vector<int>{0, 1}));
    EXPECT_EQ(snap.cpu.possible_cpus, (std::vector<int>{0, 1, 2, 3}));
}

TEST(CpuParsing, ReadsStatCountersPerCpuAndTotal) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    EXPECT_EQ(snap.cpu.total_times.user, 100u);
    EXPECT_EQ(snap.cpu.total_times.system, 50u);
    EXPECT_EQ(snap.cpu.total_times.idle, 800u);
    EXPECT_EQ(snap.cpu.total_times.iowait, 10u);
    EXPECT_EQ(snap.cpu.total_times.total, 965u);

    TempTree guest_tree;
    write_standard_cpu(guest_tree);
    guest_tree.write("proc/stat", "cpu 100 20 30 400 5 6 7 8 90 10\\n"
                                  "cpu0 100 20 30 400 5 6 7 8 90 10\\n");
    const auto guest_snap = gpu_cpu::Snapshot::collect(guest_tree.config());
    EXPECT_EQ(guest_snap.cpu.total_times.total, 576u);
    EXPECT_EQ(guest_snap.cpu.total_times.guest, 90u);

    ASSERT_EQ(snap.cpu.cpus.size(), 2u);
    EXPECT_EQ(snap.cpu.cpus[0].times.user, 50u);
    EXPECT_EQ(snap.cpu.cpus[0].times.idle, 400u);
    EXPECT_EQ(snap.cpu.cpus[1].times.softirq, 2u);
}

TEST(CpuParsing, HandlesEmptyProcGracefully) {
    TempTree t;
    t.write("pci.ids", kMinimalPciIds);
    auto snap = gpu_cpu::Snapshot::collect(t.config());
    EXPECT_TRUE(snap.cpu.cpus.empty());
    EXPECT_EQ(snap.cpu.logical_count, 0);
    EXPECT_TRUE(snap.gpus.empty());
    // Serialising an empty snapshot must not throw or emit invalid JSON.
    std::string json = gpu_cpu::to_json(snap);
    EXPECT_FALSE(json.empty());
    EXPECT_EQ(json.front(), '{');
    EXPECT_EQ(json.back(), '}');
}

// ===========================================================================
// Utilisation
// ===========================================================================

TEST(Utilisation, DeltasProducePercentages) {
    gpu_cpu::CpuTimes prev;
    prev.user = 100;
    prev.system = 50;
    prev.idle = 800;
    prev.total = 950;

    gpu_cpu::CpuTimes cur = prev;
    cur.user += 40;
    cur.system += 10;
    cur.idle += 50;
    cur.total += 100;

    auto s = gpu_cpu::UsageSample::delta(prev, cur);
    ASSERT_TRUE(s.valid);
    EXPECT_DOUBLE_EQ(s.user_percent, 40.0);
    EXPECT_DOUBLE_EQ(s.system_percent, 10.0);
    EXPECT_DOUBLE_EQ(s.idle_percent, 50.0);
    EXPECT_DOUBLE_EQ(s.usage_percent, 50.0);
    EXPECT_EQ(s.total_delta, 100u);
}

TEST(Utilisation, IdleOnlyMeansZeroUsage) {
    gpu_cpu::CpuTimes prev;
    prev.total = 1000;
    prev.idle = 1000;
    gpu_cpu::CpuTimes cur = prev;
    cur.idle += 100;
    cur.total += 100;

    auto s = gpu_cpu::UsageSample::delta(prev, cur);
    ASSERT_TRUE(s.valid);
    EXPECT_DOUBLE_EQ(s.usage_percent, 0.0);
    EXPECT_DOUBLE_EQ(s.idle_percent, 100.0);
}

TEST(Utilisation, BusyOnlyMeansFullUsage) {
    gpu_cpu::CpuTimes prev;
    prev.total = 1000;
    gpu_cpu::CpuTimes cur = prev;
    cur.user += 100;
    cur.total += 100;

    auto s = gpu_cpu::UsageSample::delta(prev, cur);
    ASSERT_TRUE(s.valid);
    EXPECT_DOUBLE_EQ(s.usage_percent, 100.0);
}

TEST(Utilisation, RejectsRegressingCounters) {
    gpu_cpu::CpuTimes prev;
    prev.total = 1000;
    gpu_cpu::CpuTimes cur = prev;
    cur.total = 900; // counters went backwards (suspend/resume, hotplug)
    auto s = gpu_cpu::UsageSample::delta(prev, cur);
    EXPECT_FALSE(s.valid);
}

TEST(Utilisation, TrackerAccumulatesPerCpuHistory) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    gpu_cpu::UtilizationTracker tracker;
    auto first = tracker.update_tree(gpu_cpu::Snapshot::collect(t.config()).cpu);
    EXPECT_TRUE(first.valid);
    ASSERT_EQ(first.per_cpu.size(), 2u);
    // The first sample has no baseline, so it must report zero, not garbage.
    EXPECT_DOUBLE_EQ(first.per_cpu[0].usage_percent, 0.0);

    // Advance the counters.
    t.write("proc/stat",
            "cpu  140 0 60 850 10 0 5 0 0 0\n"
            "cpu0 70 0 30 425 5 0 3 0 0 0\n"
            "cpu1 70 0 30 425 5 0 2 0 0 0\n");

    auto second = tracker.update_tree(gpu_cpu::Snapshot::collect(t.config()).cpu);
    ASSERT_EQ(second.per_cpu.size(), 2u);
    ASSERT_TRUE(second.per_cpu[0].valid);
    EXPECT_GT(second.per_cpu[0].usage_percent, 0.0);
    EXPECT_LE(second.per_cpu[0].usage_percent, 100.0);
    EXPECT_TRUE(second.total.valid);
    EXPECT_GT(second.total.usage_percent, 0.0);
}

TEST(Utilisation, TrackerResetClearsBaseline) {
    gpu_cpu::UtilizationTracker tracker;
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);
    tracker.prime(gpu_cpu::Snapshot::collect(t.config()).cpu);
    tracker.reset();

    auto tree = tracker.update_tree(gpu_cpu::Snapshot::collect(t.config()).cpu);
    EXPECT_DOUBLE_EQ(tree.total.usage_percent, 0.0);
}

TEST(Utilisation, UpdateOnSnapshotUsesAggregateCounters) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);

    gpu_cpu::UtilizationTracker tracker;
    auto s1 = gpu_cpu::Snapshot::collect(t.config());
    auto u1 = tracker.update(s1);
    EXPECT_TRUE(u1.valid);

    t.write("proc/stat", "cpu  150 0 50 900 10 0 5 0 0 0\n");
    auto s2 = gpu_cpu::Snapshot::collect(t.config());
    auto u2 = tracker.update(s2);
    ASSERT_TRUE(u2.valid);
    EXPECT_GT(u2.total_delta, 0u);
    EXPECT_LE(u2.usage_percent, 100.0);
}

// ===========================================================================
// GPU: AMD
// ===========================================================================

TEST(GpuAmd, ReadsIdentityAndPcieLink) {
    TempTree t;
    write_standard_cpu(t);
    write_amd_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];

    EXPECT_EQ(g.vendor, "amd");
    EXPECT_EQ(g.backend, "amd");
    EXPECT_EQ(g.pci_vendor_id, 0x1002u);
    EXPECT_EQ(g.pci_device_id, 0x744cu);
    EXPECT_EQ(g.pci_slot, "0000:03:00.0");
    // amdgpu's product_name is the most specific name available.
    EXPECT_EQ(g.model_name, "AMD Radeon RX 7900 XTX");
    EXPECT_EQ(g.pcie_gen_current, 4);
    EXPECT_EQ(g.pcie_gen_max, 5);
    EXPECT_EQ(g.pcie_width_current, 16);
    EXPECT_EQ(g.pcie_width_max, 16);
    EXPECT_EQ(g.link_speed_string, "16.0 GT/s PCIe");
}

TEST(GpuAmd, ReadsBusyPercentAndVram) {
    TempTree t;
    write_standard_cpu(t);
    write_amd_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];

    EXPECT_DOUBLE_EQ(g.utilization_percent, 42.0);
    EXPECT_DOUBLE_EQ(g.memory_utilization_percent, 7.0);
    EXPECT_EQ(g.vram_total_bytes, 17179869184ull);
    EXPECT_EQ(g.vram_used_bytes, 2147483648ull);
    EXPECT_EQ(g.gtt_total_bytes, 8589934592ull);
    EXPECT_EQ(g.gtt_used_bytes, 1073741824ull);
}

TEST(GpuAmd, ReadsClocksFansAndTemperatures) {
    TempTree t;
    write_standard_cpu(t);
    write_amd_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];

    EXPECT_EQ(g.core_clock_mhz, 2500);
    EXPECT_EQ(g.memory_clock_mhz, 1250);
    EXPECT_EQ(g.fan_rpm, 1450);
    ASSERT_TRUE(g.temperature_celsius.has_value());
    EXPECT_DOUBLE_EQ(*g.temperature_celsius, 56.0);
    EXPECT_DOUBLE_EQ(g.power_watts, 120.0);

    ASSERT_EQ(g.temperatures.size(), 3u);
    EXPECT_EQ(g.temperatures[0].label, "edge");
    EXPECT_DOUBLE_EQ(g.temperatures[0].celsius, 56.0);
    EXPECT_EQ(g.temperatures[1].label, "junction");
    EXPECT_DOUBLE_EQ(g.temperatures[1].celsius, 61.0);
    EXPECT_EQ(g.temperatures[2].label, "mem");
}

// ===========================================================================
// GPU: Intel
// ===========================================================================

TEST(GpuIntel, ReadsI915FrequenciesAndDriver) {
    TempTree t;
    write_standard_cpu(t);
    write_intel_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];

    EXPECT_EQ(g.backend, "intel");
    EXPECT_EQ(g.vendor, "intel");
    EXPECT_EQ(g.driver, "i915");
    EXPECT_EQ(g.core_clock_mhz, 900);
    EXPECT_EQ(g.core_clock_max_mhz, 1250);
    EXPECT_EQ(g.model_name, "Raptor Lake-P [Iris Xe Graphics]");
}

TEST(GpuIntel, UnknownLinkSpeedBecomesZeroGeneration) {
    TempTree t;
    write_standard_cpu(t);
    write_intel_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];
    EXPECT_EQ(g.pcie_gen_current, 0);
    EXPECT_EQ(g.pcie_gen_max, 0);
    EXPECT_EQ(g.pcie_width_current, 0);
    // max_link_width is a bitmask on Intel (255 == unknown).
    EXPECT_EQ(g.pcie_width_max, 255);
}

TEST(GpuIntel, FallsBackToRpsFrequencyWhenGtFileMissing) {
    TempTree t;
    write_standard_cpu(t);
    write_intel_card(t);
    t.write("pci.ids", kMinimalPciIds);
    // Remove the top-level gt_cur_freq_mhz: the per-GT node must be used.
    fs::remove(t.root() / "sys/class/drm/card1/gt_cur_freq_mhz");

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    EXPECT_EQ(snap.gpus[0].core_clock_mhz, 300);
}

// ===========================================================================
// GPU: NVIDIA
// ===========================================================================

TEST(GpuNvidia, IdentityWorksWithoutNvml) {
    TempTree t;
    write_standard_cpu(t);
    write_nvidia_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];

    EXPECT_EQ(g.backend, "nvidia");
    EXPECT_EQ(g.vendor, "nvidia");
    EXPECT_EQ(g.pci_slot, "0000:01:00.0");
    EXPECT_EQ(g.model_name, "AD102 [GeForce RTX 4090]");
    EXPECT_EQ(g.pcie_gen_current, 4);
    EXPECT_EQ(g.pcie_width_current, 16);
    // No NVML here: telemetry stays at defaults rather than failing.
    EXPECT_EQ(g.vram_total_bytes, 0u);
    EXPECT_EQ(g.core_clock_mhz, 0);
}

TEST(GpuNvidia, ReadsTelemetryThroughDlopenNvml) {
    TempTree t;
    write_standard_cpu(t);
    write_nvidia_card(t);
    t.write("pci.ids", kMinimalPciIds);

    gpu_cpu::Config cfg = t.config();
    cfg.nvidia_ml_lib = LSWTM_NVML_STUB_PATH;

    auto snap = gpu_cpu::Snapshot::collect(cfg);
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];

    EXPECT_DOUBLE_EQ(g.utilization_percent, 37.0);
    EXPECT_DOUBLE_EQ(g.memory_utilization_percent, 12.0);
    EXPECT_EQ(g.vram_total_bytes, 24ULL * 1024 * 1024 * 1024);
    EXPECT_EQ(g.vram_used_bytes, 4ULL * 1024 * 1024 * 1024);
    EXPECT_EQ(g.vram_free_bytes, 20ULL * 1024 * 1024 * 1024);
    EXPECT_EQ(g.core_clock_mhz, 2520);
    EXPECT_EQ(g.memory_clock_mhz, 10501);
    EXPECT_EQ(g.fan_percent, 45);
    ASSERT_TRUE(g.temperature_celsius.has_value());
    EXPECT_DOUBLE_EQ(*g.temperature_celsius, 63.0);
    EXPECT_DOUBLE_EQ(g.power_watts, 350.0);
    EXPECT_EQ(g.pcie_gen_current, 4);
    EXPECT_EQ(g.pcie_width_current, 16);
    EXPECT_EQ(g.model_name, "NVIDIA GeForce RTX 4090");
}

TEST(GpuNvidia, MissingNvmlLibraryDegradesGracefully) {
    TempTree t;
    write_standard_cpu(t);
    write_nvidia_card(t);
    t.write("pci.ids", kMinimalPciIds);

    gpu_cpu::Config cfg = t.config();
    cfg.nvidia_ml_lib = "/nonexistent/libnvidia-ml.so.1";

    auto snap = gpu_cpu::Snapshot::collect(cfg);
    ASSERT_EQ(snap.gpus.size(), 1u);
    EXPECT_EQ(snap.gpus[0].model_name, "AD102 [GeForce RTX 4090]");
    EXPECT_EQ(snap.gpus[0].vram_total_bytes, 0u);
}

// ===========================================================================
// GPU: discovery edge cases
// ===========================================================================

TEST(GpuDiscovery, ModelFallsBackToLspciThenToIdTriplet) {
    TempTree t;
    write_standard_cpu(t);
    write_nvidia_card(t);
    // Empty PCI ID database: the fallback identifier must still be usable.
    t.write("pci.ids", "");

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];
    EXPECT_FALSE(g.model_name.empty());
    EXPECT_NE(g.model_name.find("10de"), std::string::npos);
}

TEST(GpuDiscovery, PciOnlyDisplayDeviceIsStillReported) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);
    // No /sys/class/drm entry for this card, only the PCI device.
    const std::string pci = "sys/devices/pci0000:00/0000:05:00.0";
    t.write(pci + "/vendor", "0x10de\n");
    t.write(pci + "/device", "0x2684\n");
    t.write(pci + "/class", "0x030000\n");
    t.write(pci + "/current_link_speed", "16.0 GT/s PCIe\n");
    t.write(pci + "/current_link_width", "16\n");
    t.symlink("../../../devices/pci0000:00/0000:05:00.0", "sys/bus/pci/devices/0000:05:00.0");

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    EXPECT_EQ(snap.gpus[0].model_name, "AD102 [GeForce RTX 4090]");
    EXPECT_EQ(snap.gpus[0].pcie_gen_current, 4);
}

TEST(GpuDiscovery, NonDisplayPciDevicesAreIgnored) {
    TempTree t;
    write_standard_cpu(t);
    t.write("pci.ids", kMinimalPciIds);
    const std::string pci = "sys/devices/pci0000:00/0000:00:1f.3";
    t.write(pci + "/vendor", "0x8086\n");
    t.write(pci + "/device", "0x51ca\n");
    t.write(pci + "/class", "0x040300\n"); // audio, not display
    t.symlink("../../../devices/pci0000:00/0000:00:1f.3", "sys/bus/pci/devices/0000:00:1f.3");

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    EXPECT_TRUE(snap.gpus.empty());
}

TEST(GpuDiscovery, ConnectorEntriesAreNotMistakenForCards) {
    TempTree t;
    write_standard_cpu(t);
    write_intel_card(t);
    t.write("pci.ids", kMinimalPciIds);
    t.mkdir("sys/class/drm/card1-DP-1");
    t.mkdir("sys/class/drm/card1-eDP-1");

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    EXPECT_EQ(snap.gpus.size(), 1u);
    EXPECT_EQ(snap.gpus[0].backend, "intel");
}

TEST(GpuDiscovery, HwmonFansAndTemperaturesAreIndexed) {
    TempTree t;
    write_standard_cpu(t);
    write_amd_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    ASSERT_EQ(snap.gpus.size(), 1u);
    const auto& g = snap.gpus[0];
    ASSERT_FALSE(g.hwmon_path.empty());
    EXPECT_NE(g.hwmon_path.find("hwmon5"), std::string::npos);
    ASSERT_EQ(g.temperatures.size(), 3u);
    for (const auto& ts : g.temperatures) {
        EXPECT_GT(ts.millidegrees, 0);
        EXPECT_NEAR(ts.celsius, ts.millidegrees / 1000.0, 1e-9);
    }
}

// ===========================================================================
// Serialisation
// ===========================================================================

TEST(Serialisation, SnapshotJsonWellFormedAndContainsKeyFields) {
    TempTree t;
    write_standard_cpu(t);
    write_amd_card(t);
    t.write("pci.ids", kMinimalPciIds);

    auto snap = gpu_cpu::Snapshot::collect(t.config());
    std::string json = gpu_cpu::to_json(snap);

    EXPECT_EQ(json.front(), '{');
    EXPECT_EQ(json.back(), '}');
    EXPECT_NE(json.find("\"model_name\":\"Intel(R) Core(TM) i7-12700K\""), std::string::npos);
    EXPECT_NE(json.find("\"stepping\":2"), std::string::npos);
    EXPECT_NE(json.find("\"backend\":\"amd\""), std::string::npos);
    EXPECT_NE(json.find("\"pcie_gen_current\":4"), std::string::npos);
    EXPECT_NE(json.find("\"fan_rpm\":1450"), std::string::npos);
    EXPECT_NE(json.find("\"size_bytes\":49152"), std::string::npos);
    // Balanced braces.
    int depth = 0;
    for (char c : json) {
        if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') --depth;
        ASSERT_GE(depth, 0);
    }
    EXPECT_EQ(depth, 0);
}

TEST(Serialisation, UsageSampleJsonRoundTripsNumbers) {
    gpu_cpu::UsageSample s;
    s.valid = true;
    s.usage_percent = 12.5;
    s.user_percent = 10.0;
    std::string json = gpu_cpu::to_json(s);
    EXPECT_NE(json.find("\"valid\":true"), std::string::npos);
    EXPECT_NE(json.find("\"usage_percent\":12.50"), std::string::npos);
}

TEST(Serialisation, HumanSummaryMentionsHardware) {
    gpu_cpu::GpuInfo g;
    g.model_name = "Test GPU";
    g.vendor = "amd";
    g.driver = "amdgpu";
    g.pcie_gen_current = 4;
    g.pcie_width_current = 16;
    g.core_clock_mhz = 2400;
    g.temperature_celsius = 55.0;
    std::string s = gpu_cpu::to_human_summary(g);
    EXPECT_NE(s.find("Test GPU"), std::string::npos);
    EXPECT_NE(s.find("gen4"), std::string::npos);
    EXPECT_NE(s.find("2400MHz"), std::string::npos);
}

// ===========================================================================
// Live host smoke tests (skipped when a resource is unavailable)
// ===========================================================================

TEST(HostLive, CpuCollectionSucceeds) {
    if (!fs::exists("/proc/cpuinfo")) GTEST_SKIP() << "no /proc/cpuinfo";
    auto snap = gpu_cpu::Snapshot::collect();
    if (snap.cpu.cpus.empty()) GTEST_SKIP() << "no CPU information exposed";

    EXPECT_FALSE(snap.cpu.model_name.empty());
    EXPECT_GT(snap.cpu.logical_count, 0);
    EXPECT_GT(snap.cpu.physical_cores, 0);
    EXPECT_LE(snap.cpu.physical_cores, snap.cpu.logical_count);
    for (const auto& c : snap.cpu.cpus) {
        EXPECT_FALSE(c.model_name.empty());
        EXPECT_GT(c.index, -1);
    }
}

TEST(HostLive, CacheInformationIsPlausible) {
    if (!fs::exists("/sys/devices/system/cpu/cpu0/cache")) GTEST_SKIP() << "no cache sysfs";
    auto snap = gpu_cpu::Snapshot::collect();
    if (snap.cpu.caches.empty()) GTEST_SKIP() << "no cache info";
    for (const auto& c : snap.cpu.caches) {
        EXPECT_GE(c.level, 1);
        EXPECT_LE(c.level, 4);
        ASSERT_TRUE(c.size_bytes.has_value());
        EXPECT_GT(*c.size_bytes, 0u);
        EXPECT_FALSE(c.type.empty());
    }
}

TEST(HostLive, FrequenciesAreOrderedCorrectly) {
    if (!fs::exists("/sys/devices/system/cpu/cpufreq")) GTEST_SKIP() << "no cpufreq";
    auto snap = gpu_cpu::Snapshot::collect();
    for (const auto& c : snap.cpu.cpus) {
        if (!c.freq_khz) continue;
        if (c.freq_max_khz) { EXPECT_LE(*c.freq_khz, *c.freq_max_khz * 2); }
        if (c.freq_min_khz) { EXPECT_GE(*c.freq_khz, *c.freq_min_khz / 2); }
    }
}

TEST(HostLive, UtilizationIsPercentSane) {
    gpu_cpu::UtilizationTracker tracker;
    auto a = tracker.update_tree(gpu_cpu::Snapshot::collect().cpu);
    (void)a;
    auto b = tracker.update_tree(gpu_cpu::Snapshot::collect().cpu);
    EXPECT_TRUE(b.valid);
    for (const auto& u : b.per_cpu) {
        EXPECT_GE(u.usage_percent, 0.0);
        EXPECT_LE(u.usage_percent, 100.0);
    }
}

TEST(HostLive, GpuCollectionDoesNotCrash) {
    auto snap = gpu_cpu::Snapshot::collect();
    for (const auto& g : snap.gpus) {
        EXPECT_TRUE(g.available);
        EXPECT_FALSE(g.pci_slot.empty());
        EXPECT_GE(g.pcie_width_current, 0);
        EXPECT_GE(g.pcie_gen_current, 0);
        EXPECT_LE(g.utilization_percent, 100.0);
        for (const auto& ts : g.temperatures) {
            EXPECT_GT(ts.celsius, -50.0);
            EXPECT_LT(ts.celsius, 200.0);
        }
    }
    std::string json = gpu_cpu::to_json(snap);
    EXPECT_FALSE(json.empty());
}

// ===========================================================================
// intel_gpu_top fallback parsing
// ===========================================================================

TEST(IntelGpuTop, ParsesRenderEngineFromJsonSample) {
    const std::string sample =
        "{ \"period\": { \"duration\": 1000.0, \"unit\": \"ms\" },"
        "  \"engines\": {"
        "    \"Render/3D/0\": { \"busy\": 23.5, \"sema\": 0.0, \"wait\": 0.1 },"
        "    \"Video/0\": { \"busy\": 4.0 }"
        "  } }";
    auto busy = gpu_cpu::parse_intel_gpu_top_sample(sample);
    ASSERT_TRUE(busy.has_value());
    EXPECT_DOUBLE_EQ(*busy, 23.5);
}

TEST(IntelGpuTop, ParsesBusyWhenRenderEngineIsAbsent) {
    const std::string sample =
        "{ \"engines\": { \"Video/0\": { \"busy\": 4.0 }, \"Compute/0\": { \"busy\": 9.5 } } }";
    auto busy = gpu_cpu::parse_intel_gpu_top_sample(sample);
    ASSERT_TRUE(busy.has_value());
    EXPECT_DOUBLE_EQ(*busy, 4.0);
}

TEST(IntelGpuTop, ParsesPlainTableOutput) {
    const std::string table =
        "Intel(R) GPU top\n"
        "Render/3D/0           12.34   0.00 0.00 0.00\n"
        "Video/0                1.00   0.00\n";
    auto busy = gpu_cpu::parse_intel_gpu_top_sample(table);
    ASSERT_TRUE(busy.has_value());
    EXPECT_DOUBLE_EQ(*busy, 12.34);
}

TEST(IntelGpuTop, ReturnsNulloptOnUnusableSample) {
    EXPECT_FALSE(gpu_cpu::parse_intel_gpu_top_sample("").has_value());
    EXPECT_FALSE(gpu_cpu::parse_intel_gpu_top_sample("no data here").has_value());
    EXPECT_FALSE(gpu_cpu::parse_intel_gpu_top_sample("{ \"engines\": {} }").has_value());
}

TEST(IntelGpuTop, UsesToolWhenConfiguredPathIsExecutable) {
    TempTree t;
    write_standard_cpu(t);
    write_intel_card(t);
    t.write("pci.ids", kMinimalPciIds);

    // A stand-in executable that prints one intel_gpu_top JSON sample.
    const std::string fake = (t.root() / "fake_intel_gpu_top").string();
    {
        std::ofstream out(fake, std::ios::trunc);
        out << "#!/bin/sh\n"
            << "cat <<'JSON'\n"
            << "{ \"engines\": { \"Render/3D/0\": { \"busy\": 55.5 } } }\n"
            << "JSON\n";
    }
    ASSERT_EQ(::chmod(fake.c_str(), 0755), 0);

    gpu_cpu::Config cfg = t.config();
    cfg.intel_gpu_top_path = fake;

    auto snap = gpu_cpu::Snapshot::collect(cfg);
    ASSERT_EQ(snap.gpus.size(), 1u);
    EXPECT_DOUBLE_EQ(snap.gpus[0].utilization_percent, 55.5);
}
