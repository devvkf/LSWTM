// main_ui.cpp — LSWTM: a dark-mode Linux Task Manager in the style of the
// Windows 11 Task Manager "Performance" tab.
//
// Stack: Dear ImGui + ImPlot + SDL2 + OpenGL3 (all fetched via CMake
// FetchContent, so the build works offline once .deps/ is populated).
//
// Data sources (all in-process, no polling thread):
//   * gpu_cpu::Snapshot  — CPU identity/topology/frequencies, GPU identity,
//                          PCIe link state, driver, VRAM, temperatures
//   * procnet::Collector — processes, memory, disks, network, plus the
//                          signal/renice helpers used by the context menu
//
// The UI is a single immediate-mode pass, sampled at 2 Hz for the history
// sparklines and refreshed every frame for the cheap readouts.

#include <SDL.h>
#include <SDL_opengl.h>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_opengl3.h"
#include "implot.h"

#include "gpu_cpu.hpp"
#include "host_snapshot.hpp"
// proc_net.cpp is a single-TU collector: include only its declarations here.
#include "proc_net.cpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <iomanip>
#include <fstream>
#include <limits.h>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------

std::string fmt_bytes(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(bytes);
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    if (i == 0) return std::to_string(bytes) + " B";
    char buf[64];
    if (v >= 100.0) std::snprintf(buf, sizeof(buf), "%.0f %s", v, units[i]);
    else if (v >= 10.0) std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[i]);
    else std::snprintf(buf, sizeof(buf), "%.2f %s", v, units[i]);
    return buf;
}

std::string fmt_rate(double bps) {
    if (bps < 0) bps = 0;
    return fmt_bytes(static_cast<uint64_t>(bps)) + "/s";
}

std::string fmt_pct(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.0f%%", v);
    return buf;
}

std::string fmt_ghz(double khz) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f GHz", khz / 1000000.0);
    return buf;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// ---------------------------------------------------------------------------
// Small filesystem helpers for identity data the collectors do not cover:
// NVMe model/firmware/PCIe link, memory speed (SMBIOS), GPU driver version.
// ---------------------------------------------------------------------------

std::optional<std::string> read_first_line(const std::string& path) {
    std::ifstream f(path);
    if (!f) return std::nullopt;
    std::string line;
    if (!std::getline(f, line)) return std::nullopt;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return line;
}

// Resolve the PCI address of a block device by walking up sysfs.
std::string pci_address_of(const std::string& sys_block_path) {
    char resolved[PATH_MAX];
    if (!realpath(sys_block_path.c_str(), resolved)) return {};
    std::string cur(resolved);
    for (int i = 0; i < 8; ++i) {
        auto slash = cur.rfind('/');
        if (slash == std::string::npos) break;
        std::string name = cur.substr(slash + 1);
        // PCI function names look like 0000:00:06.0
        if (name.size() >= 12 && name[4] == ':' && name[7] == ':') return name;
        cur = cur.substr(0, slash);
    }
    return {};
}

// NVMe identity + link state, straight from sysfs.
struct NvmeInfo {
    std::string model;
    std::string firmware;
    std::string serial;
    std::string link_speed;
    int link_width = 0;
    std::string max_link_speed;
    int max_link_width = 0;
    std::string pci_slot;
    uint64_t size_bytes = 0;
};

std::optional<NvmeInfo> probe_nvme(const std::string& device) {
    if (device.empty()) return std::nullopt;
    std::string base = "/sys/block/" + device;
    std::ifstream test(base + "/device/model");
    if (!test) return std::nullopt;

    NvmeInfo n;
    if (auto v = read_first_line(base + "/device/model")) n.model = *v;
    if (auto v = read_first_line(base + "/device/firmware_rev")) n.firmware = *v;
    if (auto v = read_first_line(base + "/device/serial")) n.serial = *v;
    if (auto v = read_first_line(base + "/size")) n.size_bytes = std::strtoull(v->c_str(), nullptr, 10) * 512ull;

    n.pci_slot = pci_address_of(base + "/device");
    if (!n.pci_slot.empty()) {
        std::string p = "/sys/bus/pci/devices/" + n.pci_slot;
        if (auto v = read_first_line(p + "/current_link_speed")) n.link_speed = *v;
        if (auto v = read_first_line(p + "/current_link_width")) n.link_width = std::atoi(v->c_str());
        if (auto v = read_first_line(p + "/max_link_speed")) n.max_link_speed = *v;
        if (auto v = read_first_line(p + "/max_link_width")) n.max_link_width = std::atoi(v->c_str());
    }
    return n;
}

// Memory speed: dmidecode needs root, but the values are also in the SMBIOS
// tables when readable. Try the tool once (cheap, cached) and fall back to
// "—" — never invent a number.
std::string probe_memory_speed() {
    static std::string cached;
    static bool done = false;
    if (done) return cached;
    done = true;

    // SMBIOS type 17 ("Memory Device") field "Speed" / "Configured Memory Speed".
    if (FILE* p = popen("dmidecode -t 17 2>/dev/null", "r")) {
        char buf[512];
        while (fgets(buf, sizeof(buf), p)) {
            std::string s(buf);
            auto pos = s.find("Configured Memory Speed:");
            if (pos == std::string::npos) pos = s.find("Speed:");
            if (pos == std::string::npos) continue;
            auto colon = s.find(':', pos);
            std::string rest = s.substr(colon + 1);
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.erase(rest.begin());
            while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r' || rest.back() == ' ')) rest.pop_back();
            if (rest.find("MT/s") != std::string::npos && rest.find("Unknown") == std::string::npos) {
                cached = rest;
                break;
            }
        }
        pclose(p);
    }
    return cached;
}

// Memory DIMM type from EDAC (readable without root on most kernels).
struct MemoryHardware {
    std::string type;     // "DDR4"
    int dimms = 0;
    std::string speed;    // "4800 MT/s" or ""
};

MemoryHardware probe_memory_hardware() {
    MemoryHardware h;
    DIR* d = opendir("/sys/devices/system/edac/mc");
    if (!d) return h;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] != 'm') continue;
        std::string base = std::string("/sys/devices/system/edac/mc/") + e->d_name;
        DIR* dd = opendir(base.c_str());
        if (!dd) continue;
        while (dirent* de = readdir(dd)) {
            if (std::strncmp(de->d_name, "dimm", 4) != 0) continue;
            ++h.dimms;
            if (auto t = read_first_line(base + "/" + de->d_name + "/dimm_mem_type")) {
                auto p = t->find("DDR");
                if (p != std::string::npos) h.type = t->substr(p);
            }
        }
        closedir(dd);
    }
    closedir(d);
    h.speed = probe_memory_speed();
    return h;
}

// GPU driver version, from the driver-specific procfs/sysfs nodes.
std::string probe_driver_version(const std::string& driver) {
    if (driver == "nvidia") {
        if (FILE* f = fopen("/proc/driver/nvidia/version", "r")) {
            char buf[256];
            std::string out;
            if (fgets(buf, sizeof(buf), f)) {
                // "NVRM version: NVIDIA UNIX x86_64 Kernel Module  535.104.05  ..."
                std::string s(buf);
                auto p = s.find("Module");
                if (p != std::string::npos) {
                    std::istringstream ss(s.substr(p + 6));
                    std::string ver;
                    ss >> ver;
                    out = ver;
                }
            }
            fclose(f);
            return out;
        }
        return {};
    }
    if (driver == "amdgpu") {
        if (auto v = read_first_line("/sys/module/amdgpu/version")) return *v;
    }
    if (driver == "i915") {
        // i915 does not expose a version string on all kernels. Use the
        // running kernel release, which identifies the driver build.
        if (auto v = read_first_line("/sys/module/i915/version")) return *v;
        if (FILE* f = popen("uname -r 2>/dev/null", "r")) {
            char buf[128];
            std::string out;
            if (fgets(buf, sizeof(buf), f)) {
                out = buf;
                while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
            }
            pclose(f);
            if (!out.empty()) return "kernel " + out;
        }
    }
    if (driver == "xe") {
        if (auto v = read_first_line("/sys/module/xe/version")) return *v;
    }
    return {};
}

// GPU VBIOS + driver version from the DRM device.
std::string probe_vbios(const std::string& pci_slot) {
    if (pci_slot.empty()) return {};
    if (auto v = read_first_line("/sys/bus/pci/devices/" + pci_slot + "/vbios_version")) return *v;
    return {};
}

// ---------------------------------------------------------------------------
// Sparkline history: a fixed 60-sample window per metric.
// ---------------------------------------------------------------------------

template <typename T, int N>
struct History {
    std::array<T, N> data{};
    int count = 0;

    void push(T v) {
        if (count < N) {
            data[count++] = v;
        } else {
            std::move(data.begin() + 1, data.end(), data.begin());
            data[N - 1] = v;
        }
    }
    const T* ptr() const { return data.data(); }
};

// Two samples per second × 60 seconds = 120 points.
constexpr int kHistorySamples = 120;
using HistF = History<float, kHistorySamples>;

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------

enum class Page { Cpu, Memory, Disk, Gpu, Processes };

struct GpuView {
    gpu_cpu::GpuInfo info;
    std::string driver_version;
    std::string vbios;
    float util = 0.0f;
    HistF util_hist;
    bool present = false;
};

struct DiskView {
    std::string name;          // "nvme0n1"
    std::string model;
    std::string transport;     // "nvme"
    std::string firmware;
    std::string serial;
    uint64_t size_bytes = 0;
    std::string link_speed;
    int link_width = 0;
    std::string max_link_speed;
    int max_link_width = 0;
    double read_bps = 0.0;
    double write_bps = 0.0;
    float active = 0.0f;
    HistF active_hist;
};

struct AppState {
    // Collectors
    procnet::Collector proc_collector;
    gpu_cpu::UtilizationTracker cpu_tracker;

    // CPU
    gpu_cpu::CpuCollection cpu;
    float cpu_util = 0.0f;
    HistF cpu_hist;
    std::vector<float> core_util;
    std::vector<HistF> core_hist;
    double current_mhz = 0.0;
    double max_mhz = 0.0;
    double base_mhz = 0.0;
    bool have_cpu_sample = false;

    // Memory
    procnet::MemoryInfo mem;
    float mem_util = 0.0f;
    HistF mem_hist;
    MemoryHardware mem_hw;

    // Disks
    std::vector<DiskView> disks;
    int selected_disk = 0;

    // GPUs
    std::vector<GpuView> gpus;
    int selected_gpu = 0;

    // Processes
    std::vector<procnet::ProcessInfo> procs;
    std::string search;
    int sort_col = 0;
    bool sort_desc = true;
    int selected_pid = -1;
    std::string status_msg;
    double status_time = 0.0;

    // Timing
    double last_sample = 0.0;
    double now = 0.0;

    Page page = Page::Cpu;

    // Cached static hardware strings
    std::string mem_speed;
    std::string mem_type;
    int dimm_count = 0;
};

// ---------------------------------------------------------------------------
// Theme — a dark palette close to Windows 11's Task Manager.
// ---------------------------------------------------------------------------

void apply_dark_theme() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0.0f;
    s.ChildRounding = 4.0f;
    s.FrameRounding = 4.0f;
    s.PopupRounding = 4.0f;
    s.ScrollbarRounding = 4.0f;
    s.GrabRounding = 4.0f;
    s.TabRounding = 4.0f;
    s.WindowBorderSize = 0.0f;
    s.FrameBorderSize = 0.0f;
    s.PopupBorderSize = 1.0f;
    s.WindowPadding = ImVec2(12, 12);
    s.FramePadding = ImVec2(8, 5);
    s.ItemSpacing = ImVec2(8, 6);
    s.CellPadding = ImVec2(8, 5);
    s.ScrollbarSize = 12.0f;

    ImVec4* c = s.Colors;
    const ImVec4 bg     = ImVec4(0.078f, 0.086f, 0.102f, 1.00f); // #14161a
    const ImVec4 panel  = ImVec4(0.110f, 0.122f, 0.145f, 1.00f); // #1c1f25
    const ImVec4 panel2 = ImVec4(0.137f, 0.153f, 0.180f, 1.00f); // #23272e
    const ImVec4 accent = ImVec4(0.290f, 0.616f, 0.980f, 1.00f); // #4a9dfa
    const ImVec4 text   = ImVec4(0.910f, 0.925f, 0.945f, 1.00f);
    const ImVec4 muted  = ImVec4(0.580f, 0.620f, 0.680f, 1.00f);

    c[ImGuiCol_Text]                 = text;
    c[ImGuiCol_TextDisabled]         = muted;
    c[ImGuiCol_WindowBg]             = bg;
    c[ImGuiCol_ChildBg]              = panel;
    c[ImGuiCol_PopupBg]              = ImVec4(0.10f, 0.11f, 0.13f, 0.98f);
    c[ImGuiCol_Border]               = ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
    c[ImGuiCol_BorderShadow]         = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]              = panel2;
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.18f, 0.20f, 0.24f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.22f, 0.25f, 0.30f, 1.00f);
    c[ImGuiCol_TitleBg]              = bg;
    c[ImGuiCol_TitleBgActive]        = bg;
    c[ImGuiCol_TitleBgCollapsed]     = bg;
    c[ImGuiCol_MenuBarBg]            = panel;
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.06f, 0.07f, 0.08f, 1.0f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.25f, 0.28f, 0.33f, 1.0f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.32f, 0.36f, 0.42f, 1.0f);
    c[ImGuiCol_ScrollbarGrabActive]  = accent;
    c[ImGuiCol_CheckMark]            = accent;
    c[ImGuiCol_SliderGrab]           = accent;
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.45f, 0.72f, 1.00f, 1.00f);
    c[ImGuiCol_Button]               = panel2;
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.20f, 0.23f, 0.28f, 1.0f);
    c[ImGuiCol_ButtonActive]         = accent;
    c[ImGuiCol_Header]               = ImVec4(0.20f, 0.24f, 0.30f, 1.0f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.24f, 0.29f, 0.36f, 1.0f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.29f, 0.616f, 0.980f, 0.55f);
    c[ImGuiCol_Separator]            = ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
    c[ImGuiCol_SeparatorHovered]     = accent;
    c[ImGuiCol_SeparatorActive]      = accent;
    c[ImGuiCol_ResizeGrip]           = ImVec4(0.25f, 0.28f, 0.33f, 0.5f);
    c[ImGuiCol_ResizeGripHovered]    = accent;
    c[ImGuiCol_ResizeGripActive]     = accent;
    c[ImGuiCol_Tab]                  = panel;
    c[ImGuiCol_TabHovered]           = ImVec4(0.20f, 0.23f, 0.28f, 1.0f);
    c[ImGuiCol_TabSelected]          = panel2;
    c[ImGuiCol_TabDimmed]            = bg;
    c[ImGuiCol_TabDimmedSelected]    = panel;
    c[ImGuiCol_PlotLines]            = accent;
    c[ImGuiCol_PlotLinesHovered]     = ImVec4(1.0f, 0.60f, 0.35f, 1.0f);
    c[ImGuiCol_PlotHistogram]        = accent;
    c[ImGuiCol_PlotHistogramHovered] = ImVec4(1.0f, 0.60f, 0.35f, 1.0f);
    c[ImGuiCol_TableHeaderBg]        = panel2;
    c[ImGuiCol_TableBorderStrong]    = ImVec4(1.0f, 1.0f, 1.0f, 0.12f);
    c[ImGuiCol_TableBorderLight]     = ImVec4(1.0f, 1.0f, 1.0f, 0.06f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
    c[ImGuiCol_TextSelectedBg]       = ImVec4(0.29f, 0.616f, 0.980f, 0.35f);
    c[ImGuiCol_NavCursor]            = accent;
    c[ImGuiCol_DragDropTarget]       = accent;
    c[ImGuiCol_ModalWindowDimBg]     = ImVec4(0, 0, 0, 0.5f);
}

// ---------------------------------------------------------------------------
// Reusable widgets
// ---------------------------------------------------------------------------

const ImVec4 kMuted = ImVec4(0.58f, 0.62f, 0.68f, 1.0f);
const ImVec4 kBright = ImVec4(0.96f, 0.97f, 0.98f, 1.0f);

// A filled sparkline (line + soft area), locked to a 0..y_max window.
void draw_sparkline(const char* id, const HistF& hist, float y_max, ImU32 col, float height) {
    if (hist.count < 2) {
        ImGui::Dummy(ImVec2(0, height));
        return;
    }
    ImPlot::PushStyleColor(ImPlotCol_FrameBg, ImVec4(0.09f, 0.10f, 0.12f, 1.0f));
    ImPlot::PushStyleColor(ImPlotCol_PlotBg, ImVec4(0.09f, 0.10f, 0.12f, 1.0f));
    ImPlot::PushStyleColor(ImPlotCol_AxisGrid, ImVec4(1, 1, 1, 0.05f));
    ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, ImVec2(4, 4));

    if (ImPlot::BeginPlot(id, ImVec2(-1, height), ImPlotFlags_NoFrame | ImPlotFlags_NoLegend |
                                                     ImPlotFlags_NoMouseText | ImPlotFlags_NoTitle)) {
        ImPlot::SetupAxes(nullptr, nullptr,
                          ImPlotAxisFlags_NoLabel | ImPlotAxisFlags_NoTickMarks | ImPlotAxisFlags_NoTickLabels |
                              ImPlotAxisFlags_NoGridLines | ImPlotAxisFlags_Lock,
                          ImPlotAxisFlags_NoLabel | ImPlotAxisFlags_NoTickMarks | ImPlotAxisFlags_NoTickLabels |
                              ImPlotAxisFlags_NoGridLines | ImPlotAxisFlags_Lock);
        ImPlot::SetupAxesLimits(0, kHistorySamples - 1, 0, y_max, ImPlotCond_Always);

        ImVec4 fill = ImGui::ColorConvertU32ToFloat4(col);
        fill.w = 0.18f;
        ImPlot::PushStyleColor(ImPlotCol_Fill, fill);
        ImPlot::PlotShaded("##area", hist.ptr(), hist.count, 0.0);
        ImPlot::PopStyleColor();

        ImPlot::PushStyleColor(ImPlotCol_Line, col);
        ImPlot::PushStyleVar(ImPlotStyleVar_LineWeight, 2.0f);
        ImPlot::PlotLine("##line", hist.ptr(), hist.count, 1.0, 0.0, ImPlotLineFlags_None);
        ImPlot::PopStyleVar();
        ImPlot::PopStyleColor();

        ImPlot::EndPlot();
    }
    ImPlot::PopStyleVar();
    ImPlot::PopStyleColor(3);
}

// A compact per-core sparkline.
void draw_core_sparkline(const HistF& hist, float y_max, ImU32 col) {
    ImPlot::PushStyleColor(ImPlotCol_FrameBg, ImVec4(0.09f, 0.10f, 0.12f, 1.0f));
    ImPlot::PushStyleColor(ImPlotCol_PlotBg, ImVec4(0.09f, 0.10f, 0.12f, 1.0f));
    if (ImPlot::BeginPlot("##core", ImVec2(180, 44), ImPlotFlags_NoFrame | ImPlotFlags_NoLegend |
                                                         ImPlotFlags_NoMouseText | ImPlotFlags_NoTitle)) {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations | ImPlotAxisFlags_Lock,
                          ImPlotAxisFlags_NoDecorations | ImPlotAxisFlags_Lock);
        ImPlot::SetupAxesLimits(0, kHistorySamples - 1, 0, y_max, ImPlotCond_Always);
        if (hist.count >= 2) {
            ImVec4 fill = ImGui::ColorConvertU32ToFloat4(col);
            fill.w = 0.16f;
            ImPlot::PushStyleColor(ImPlotCol_Fill, fill);
            ImPlot::PlotShaded("##area", hist.ptr(), hist.count, 0.0);
            ImPlot::PopStyleColor();
            ImPlot::PushStyleColor(ImPlotCol_Line, col);
            ImPlot::PushStyleVar(ImPlotStyleVar_LineWeight, 1.6f);
            ImPlot::PlotLine("##line", hist.ptr(), hist.count, 1.0, 0.0);
            ImPlot::PopStyleVar();
            ImPlot::PopStyleColor();
        }
        ImPlot::EndPlot();
    }
    ImPlot::PopStyleColor(2);
}

// A label/value row in the hardware spec tables.
void spec_row(const char* label, const std::string& value) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    ImGui::TableSetColumnIndex(1);
    ImGui::TextUnformatted(value.c_str());
}

// Big headline number + caption (Windows 11 style).
void headline(const std::string& value, const std::string& caption) {
    ImGui::PushStyleColor(ImGuiCol_Text, kBright);
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted(caption.c_str());
    ImGui::PopStyleColor();
}

// Inline secondary stat (value bold, caption muted), on the same line.
void inline_stat(const std::string& value, const std::string& caption, float spacing = 28.0f) {
    ImGui::SameLine(0, spacing);
    ImGui::PushStyleColor(ImGuiCol_Text, kBright);
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopStyleColor();
    ImGui::SameLine(0, 6);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted(caption.c_str());
    ImGui::PopStyleColor();
}

// ---------------------------------------------------------------------------
// Data acquisition
// ---------------------------------------------------------------------------

void refresh_static_hardware(AppState& st) {
    // CPU identity is stable for the lifetime of the process.
    st.cpu = gpu_cpu::Snapshot::collect().cpu;

    st.mem_hw = probe_memory_hardware();
    st.mem_type = st.mem_hw.type.empty() ? "—" : st.mem_hw.type;
    st.mem_speed = st.mem_hw.speed.empty() ? "—" : st.mem_hw.speed;
    st.dimm_count = st.mem_hw.dimms;

    // CPU frequency envelope.
    st.max_mhz = 0.0;
    st.base_mhz = 0.0;
    if (!st.cpu.cpus.empty()) {
        const auto& c0 = st.cpu.cpus.front();
        if (c0.freq_max_khz) st.max_mhz = static_cast<double>(*c0.freq_max_khz);
        if (c0.freq_base_khz) st.base_mhz = static_cast<double>(*c0.freq_base_khz);
    }
    if (st.max_mhz <= 0.0) {
        for (const auto& c : st.cpu.cpus) {
            if (c.freq_max_khz) st.max_mhz = std::max(st.max_mhz, static_cast<double>(*c.freq_max_khz));
        }
    }

    st.core_util.assign(st.cpu.cpus.size(), 0.0f);
    st.core_hist.assign(st.cpu.cpus.size(), HistF{});
}

void refresh_gpus(AppState& st) {
    auto snap = gpu_cpu::Snapshot::collect();
    st.gpus.clear();
    for (auto& g : snap.gpus) {
        GpuView v;
        v.info = g;
        v.present = g.available;
        v.driver_version = probe_driver_version(g.driver);
        v.vbios = probe_vbios(g.pci_slot);
        v.util = static_cast<float>(g.utilization_percent);
        st.gpus.push_back(std::move(v));
    }
    if (st.gpus.empty()) {
        // Still show a placeholder GPU page rather than an empty panel.
        GpuView v;
        v.present = false;
        st.gpus.push_back(std::move(v));
    }
    if (st.selected_gpu >= static_cast<int>(st.gpus.size())) st.selected_gpu = 0;
}

void refresh_disks(AppState& st) {
    // Static device enumeration / model names. The long-lived process collector
    // below remains the source of live rates and utilization.
    procnet::Collector probe;
    auto snap = probe.sample(false);

    st.disks.clear();
    for (const auto& d : snap.disks) {
        if (d.is_partition) continue;
        if (d.name.rfind("loop", 0) == 0) continue;
        DiskView v;
        v.name = d.name;
        v.model = d.model;
        v.transport = d.transport;
        v.size_bytes = d.size_bytes;

        if (auto nv = probe_nvme(d.name)) {
            if (!nv->model.empty()) v.model = nv->model;
            v.firmware = nv->firmware;
            v.serial = nv->serial;
            v.link_speed = nv->link_speed;
            v.link_width = nv->link_width;
            v.max_link_speed = nv->max_link_speed;
            v.max_link_width = nv->max_link_width;
            if (v.size_bytes == 0) v.size_bytes = nv->size_bytes;
        }
        st.disks.push_back(std::move(v));
    }
    if (st.selected_disk >= static_cast<int>(st.disks.size())) st.selected_disk = 0;
}

// One 2 Hz sample: CPU utilisation, per-core utilisation, memory, disks, GPUs,
// processes.
void take_sample(AppState& st, bool first) {
    // --- processes / memory / disks / network ---
    auto snap = st.proc_collector.sample(false);
    st.procs = std::move(snap.processes);
    st.mem = snap.mem;
    st.mem_util = static_cast<float>(snap.mem.used_percent());

    // --- CPU utilisation tree ---
    auto cpu_snap = gpu_cpu::Snapshot::collect();
    auto tree = st.cpu_tracker.update_tree(cpu_snap.cpu);
    if (tree.total.valid) {
        st.cpu_util = static_cast<float>(tree.total.usage_percent);
        st.have_cpu_sample = true;
    }
    for (size_t i = 0; i < tree.per_cpu.size() && i < st.core_util.size(); ++i) {
        if (tree.per_cpu[i].valid) {
            float v = static_cast<float>(tree.per_cpu[i].usage_percent);
            st.core_util[i] = st.core_util[i] * 0.35f + v * 0.65f;
        }
    }

    // Current frequency: average of the per-CPU "cpu MHz" values.
    {
        double sum = 0.0;
        int n = 0;
        for (const auto& c : cpu_snap.cpu.cpus) {
            if (c.freq_khz) { sum += static_cast<double>(*c.freq_khz); ++n; }
        }
        if (n > 0) st.current_mhz = sum / n;
    }

    // --- disk rates ---
    for (auto& dv : st.disks) {
        for (const auto& sd : snap.disks) {
            if (sd.name != dv.name) continue;
            dv.read_bps = sd.read_bytes_per_sec;
            dv.write_bps = sd.write_bytes_per_sec;
            dv.active = static_cast<float>(sd.util_percent);
            break;
        }
    }

    // --- GPU telemetry ---
    for (auto& gv : st.gpus) {
        for (const auto& sg : cpu_snap.gpus) {
            if (sg.pci_slot != gv.info.pci_slot) continue;
            gv.info = sg;
            gv.util = static_cast<float>(sg.utilization_percent);
            break;
        }
    }

    if (first) return;

    st.cpu_hist.push(st.cpu_util);
    st.mem_hist.push(st.mem_util);
    for (size_t i = 0; i < st.core_hist.size(); ++i) st.core_hist[i].push(st.core_util[i]);
    for (auto& dv : st.disks) dv.active_hist.push(dv.active);
    for (auto& gv : st.gpus) gv.util_hist.push(gv.util);
}

// ---------------------------------------------------------------------------
// Pages
// ---------------------------------------------------------------------------

// Hybrid-topology summary: cores grouped by their (base, max) frequency pair.
// Intel P-cores run at a higher base/max than E-cores, so the faster class is
// labelled P-cores and the slower E-cores. Returns an empty string when the
// CPU is homogeneous.
struct CoreClass {
    int cores = 0;
    int threads = 0;
    double base_khz = 0.0;
    double max_khz = 0.0;
    bool smt = false;
};

std::vector<CoreClass> classify_cores(const gpu_cpu::CpuCollection& c) {
    struct CoreAcc {
        int threads = 0;
        double base = 0.0, max = 0.0;
    };
    std::map<std::pair<int, int>, CoreAcc> by_core;
    for (const auto& cpu : c.cpus) {
        auto key = std::make_pair(cpu.physical_id, cpu.core_id);
        auto& acc = by_core[key];
        acc.threads = std::max(acc.threads, static_cast<int>(cpu.thread_siblings.size()));
        if (cpu.freq_base_khz) acc.base = static_cast<double>(*cpu.freq_base_khz);
        if (cpu.freq_max_khz) acc.max = std::max(acc.max, static_cast<double>(*cpu.freq_max_khz));
    }
    std::map<std::pair<long long, long long>, CoreClass> groups;
    for (const auto& [key, acc] : by_core) {
        auto k = std::make_pair(std::llround(acc.base / 1000.0), std::llround(acc.max / 1000.0));
        auto& g = groups[k];
        ++g.cores;
        g.threads += acc.threads;
        g.base_khz = acc.base;
        g.max_khz = acc.max;
        if (acc.threads > 1) g.smt = true;
    }
    std::vector<CoreClass> out;
    for (const auto& [k, g] : groups) out.push_back(g);
    std::sort(out.begin(), out.end(), [](const CoreClass& a, const CoreClass& b) {
        return a.base_khz != b.base_khz ? a.base_khz > b.base_khz : a.max_khz > b.max_khz;
    });
    return out;
}

std::string hybrid_summary(const std::vector<CoreClass>& classes) {
    if (classes.size() < 2) return {};
    std::string s;
    for (size_t i = 0; i < classes.size(); ++i) {
        const auto& cl = classes[i];
        const char* name = i == 0 ? "P-cores" : (i == 1 ? "E-cores" : "Cores");
        if (!s.empty()) s += " · ";
        s += std::to_string(cl.cores) + " " + name;
        if (cl.base_khz > 0 && cl.max_khz > 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), " @ %.2f GHz (max %.2f GHz)", cl.base_khz / 1e6, cl.max_khz / 1e6);
            s += buf;
        }
    }
    return s;
}

void draw_cpu_page(AppState& st) {
    const gpu_cpu::CpuCollection& c = st.cpu;
    const std::vector<CoreClass> classes = classify_cores(c);
    const std::string hybrid = hybrid_summary(classes);

    ImGui::PushStyleColor(ImGuiCol_Text, kBright);
    ImGui::TextUnformatted(c.model_name.c_str());
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::Text("%d logical processors · %d cores · %d package%s", c.logical_count, c.physical_cores,
                c.package_count, c.package_count == 1 ? "" : "s");
    if (!hybrid.empty()) ImGui::TextUnformatted(hybrid.c_str());
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // --- headline + sparkline ---
    ImGui::BeginChild("cpu_top", ImVec2(0, 190), ImGuiChildFlags_Border);
    {
        headline(fmt_pct(st.cpu_util), "Utilisation");
        inline_stat(fmt_ghz(st.current_mhz), "Speed");
        inline_stat(std::to_string(c.logical_count), "Processors");
        ImGui::Spacing();
        draw_sparkline("##cpu_hist", st.cpu_hist, 100.0f, IM_COL32(74, 157, 250, 255), 100.0f);
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // --- specs ---
    ImGui::BeginChild("cpu_specs", ImVec2(0, 0), ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
    {
        if (ImGui::BeginTable("cpu_specs_tbl", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 150);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);

            if (classes.size() > 1) {
                for (size_t i = 0; i < classes.size(); ++i) {
                    const auto& cl = classes[i];
                    const char* name = i == 0 ? "P-cores" : (i == 1 ? "E-cores" : "Cores");
                    std::string detail = std::to_string(cl.cores) + " cores";
                    if (cl.smt) detail += " (SMT)";
                    if (cl.base_khz > 0) detail += " · " + fmt_ghz(cl.base_khz);
                    if (cl.max_khz > 0) detail += " max " + fmt_ghz(cl.max_khz);
                    spec_row(name, detail);
                }
            } else {
                if (st.base_mhz > 0) spec_row("Base speed", fmt_ghz(st.base_mhz));
                if (st.max_mhz > 0) spec_row("Max speed", fmt_ghz(st.max_mhz));
            }
            spec_row("Cores", std::to_string(c.physical_cores));
            spec_row("Logical processors", std::to_string(c.logical_count));
            spec_row("SMT", c.smt_enabled ? "Enabled" : "Disabled");

            // Cache geometry, one row per level.
            const gpu_cpu::CacheInfo* l1d = nullptr;
            const gpu_cpu::CacheInfo* l1i = nullptr;
            const gpu_cpu::CacheInfo* l2 = nullptr;
            const gpu_cpu::CacheInfo* l3 = nullptr;
            for (const auto& ca : c.caches) {
                if (ca.level == 1 && ca.type == "Data") l1d = &ca;
                else if (ca.level == 1 && ca.type == "Instruction") l1i = &ca;
                else if (ca.level == 2) l2 = &ca;
                else if (ca.level == 3) l3 = &ca;
            }
            auto cache_val = [](const gpu_cpu::CacheInfo* ca) -> std::string {
                if (!ca || !ca->size_bytes) return "—";
                return fmt_bytes(*ca->size_bytes);
            };
            if (l1d) spec_row("L1 data cache", cache_val(l1d));
            if (l1i) spec_row("L1 instruction cache", cache_val(l1i));
            if (l2) spec_row("L2 cache", cache_val(l2));
            if (l3) spec_row("L3 cache", cache_val(l3));

            if (!c.microcode.empty()) spec_row("Microcode", c.microcode);
            if (!c.vendor_id.empty()) spec_row("Vendor", c.vendor_id);
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted("Logical processors");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // --- per-core grid ---
    const int cols = 4;
    ImGui::BeginChild("cpu_cores", ImVec2(0, 0), ImGuiChildFlags_Border);
    {
        for (int i = 0; i < c.logical_count; ++i) {
            if (i % cols) ImGui::SameLine();
            ImGui::PushID(i);
            ImGui::BeginGroup();

            float util = i < static_cast<int>(st.core_util.size()) ? st.core_util[i] : 0.0f;
            ImU32 col = IM_COL32(74, 157, 250, 255);
            if (util > 80.0f) col = IM_COL32(240, 90, 80, 255);
            else if (util > 50.0f) col = IM_COL32(240, 170, 60, 255);

            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::Text("CPU %d", i);
            ImGui::PopStyleColor();
            ImGui::PushStyleColor(ImGuiCol_Text, kBright);
            ImGui::Text("%.0f%%", util);
            ImGui::PopStyleColor();

            if (i < static_cast<int>(st.core_hist.size()))
                draw_core_sparkline(st.core_hist[i], 100.0f, col);

            ImGui::EndGroup();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void draw_memory_page(AppState& st) {
    const procnet::MemoryInfo& m = st.mem;

    ImGui::PushStyleColor(ImGuiCol_Text, kBright);
    ImGui::TextUnformatted(fmt_bytes(m.mem_total_kb * 1024ull).c_str());
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::Text("%s · %d DIMM%s", st.mem_type.c_str(), st.dimm_count, st.dimm_count == 1 ? "" : "s");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    ImGui::BeginChild("mem_top", ImVec2(0, 190), ImGuiChildFlags_Border);
    {
        headline(fmt_bytes(m.used_kb() * 1024ull), "In use (" + fmt_pct(m.used_percent()) + ")");
        inline_stat(fmt_bytes(m.mem_available_kb * 1024ull), "Available");
        inline_stat(fmt_bytes(m.cache_kb() * 1024ull), "Cached");
        ImGui::Spacing();
        draw_sparkline("##mem_hist", st.mem_hist, 100.0f, IM_COL32(80, 200, 140, 255), 100.0f);
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("mem_specs", ImVec2(0, 0), ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
    {
        if (ImGui::BeginTable("mem_specs_tbl", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 170);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            spec_row("Total", fmt_bytes(m.mem_total_kb * 1024ull));
            spec_row("In use", fmt_bytes(m.used_kb() * 1024ull));
            spec_row("Available", fmt_bytes(m.mem_available_kb * 1024ull));
            spec_row("Cached", fmt_bytes(m.cache_kb() * 1024ull));
            spec_row("Buffers", fmt_bytes(m.buffers_kb * 1024ull));
            spec_row("Committed", fmt_bytes(m.committed_as_kb * 1024ull));
            spec_row("Swap", m.swap_total_kb
                                  ? fmt_bytes(m.swap_used_kb() * 1024ull) + " / " + fmt_bytes(m.swap_total_kb * 1024ull)
                                  : "—");
            spec_row("Type", st.mem_type);
            spec_row("Speed", st.mem_speed);
            spec_row("DIMMs", st.dimm_count ? std::to_string(st.dimm_count) : "—");
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
}

void draw_disk_page(AppState& st) {
    if (st.disks.empty()) {
        ImGui::TextUnformatted("No disks found.");
        return;
    }
    if (st.selected_disk >= static_cast<int>(st.disks.size())) st.selected_disk = 0;
    DiskView& d = st.disks[st.selected_disk];

    ImGui::PushStyleColor(ImGuiCol_Text, kBright);
    ImGui::TextUnformatted(d.model.empty() ? d.name.c_str() : d.model.c_str());
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::Text("%s · %s", d.name.c_str(), fmt_bytes(d.size_bytes).c_str());
    ImGui::PopStyleColor();

    // Disk selector when there is more than one.
    if (st.disks.size() > 1) {
        ImGui::SameLine(0, 24);
        ImGui::SetNextItemWidth(240);
        if (ImGui::BeginCombo("##disk_sel", d.model.empty() ? d.name.c_str() : d.model.c_str())) {
            for (int i = 0; i < static_cast<int>(st.disks.size()); ++i) {
                bool sel = i == st.selected_disk;
                std::string label = (st.disks[i].model.empty() ? st.disks[i].name : st.disks[i].model) +
                                    " (" + st.disks[i].name + ")";
                if (ImGui::Selectable(label.c_str(), sel)) st.selected_disk = i;
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }
    ImGui::Spacing();

    ImGui::BeginChild("disk_top", ImVec2(0, 190), ImGuiChildFlags_Border);
    {
        headline(fmt_pct(d.active), "Active time");
        inline_stat(fmt_rate(d.read_bps), "Read");
        inline_stat(fmt_rate(d.write_bps), "Write");
        ImGui::Spacing();
        draw_sparkline("##disk_hist", d.active_hist, 100.0f, IM_COL32(255, 170, 60, 255), 100.0f);
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("disk_specs", ImVec2(0, 0), ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
    {
        if (ImGui::BeginTable("disk_specs_tbl", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 170);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            spec_row("Model", d.model.empty() ? "—" : d.model);
            spec_row("Firmware", d.firmware.empty() ? "—" : d.firmware);
            spec_row("Capacity", fmt_bytes(d.size_bytes));
            spec_row("Device", "/dev/" + d.name);
            spec_row("Transport", d.transport.empty() ? "—" : d.transport);
            if (!d.serial.empty()) spec_row("Serial", d.serial);
            spec_row("Read", fmt_rate(d.read_bps));
            spec_row("Write", fmt_rate(d.write_bps));
            if (!d.link_speed.empty())
                spec_row("PCIe link", d.link_speed + " x" + std::to_string(d.link_width));
            if (!d.max_link_speed.empty())
                spec_row("PCIe max", d.max_link_speed + " x" + std::to_string(d.max_link_width));
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
}

void draw_gpu_page(AppState& st) {
    if (st.gpus.empty()) {
        ImGui::TextUnformatted("No GPUs found.");
        return;
    }
    if (st.selected_gpu >= static_cast<int>(st.gpus.size())) st.selected_gpu = 0;
    GpuView& gv = st.gpus[st.selected_gpu];
    const gpu_cpu::GpuInfo& g = gv.info;

    ImGui::PushStyleColor(ImGuiCol_Text, kBright);
    ImGui::TextUnformatted(g.model_name.empty() ? "GPU" : g.model_name.c_str());
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    std::string sub = g.driver.empty() ? "unknown driver" : g.driver;
    if (!g.pci_slot.empty()) sub += " · " + g.pci_slot;
    ImGui::TextUnformatted(sub.c_str());
    ImGui::PopStyleColor();

    if (st.gpus.size() > 1) {
        ImGui::SameLine(0, 24);
        ImGui::SetNextItemWidth(240);
        if (ImGui::BeginCombo("##gpu_sel", g.model_name.empty() ? "GPU" : g.model_name.c_str())) {
            for (int i = 0; i < static_cast<int>(st.gpus.size()); ++i) {
                bool sel = i == st.selected_gpu;
                std::string label = "GPU " + std::to_string(i) + ": " +
                                    (st.gpus[i].info.model_name.empty() ? "unknown" : st.gpus[i].info.model_name);
                if (ImGui::Selectable(label.c_str(), sel)) st.selected_gpu = i;
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }
    ImGui::Spacing();

    ImGui::BeginChild("gpu_top", ImVec2(0, 190), ImGuiChildFlags_Border);
    {
        headline(fmt_pct(gv.util), "Utilisation");
        if (g.core_clock_mhz > 0) inline_stat(std::to_string(g.core_clock_mhz) + " MHz", "Core clock");
        if (g.memory_clock_mhz > 0) inline_stat(std::to_string(g.memory_clock_mhz) + " MHz", "Memory clock");
        ImGui::Spacing();
        draw_sparkline("##gpu_hist", gv.util_hist, 100.0f, IM_COL32(160, 120, 250, 255), 100.0f);
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::BeginChild("gpu_specs", ImVec2(0, 0), ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
    {
        if (ImGui::BeginTable("gpu_specs_tbl", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 170);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            spec_row("Adapter", g.model_name.empty() ? "—" : g.model_name);
            if (!g.vendor.empty()) spec_row("Vendor", g.vendor);
            if (!g.driver.empty()) spec_row("Driver", g.driver);
            spec_row("Driver version", gv.driver_version.empty() ? "—" : gv.driver_version);
            spec_row("VBIOS", gv.vbios.empty() ? "—" : gv.vbios);

            // PCIe link state.  Integrated GPUs commonly report "Unknown"
            // speed and width 0/255; only show a value that is real.
            auto valid_gen = [](int gen) { return gen >= 1 && gen <= 7; };
            auto valid_width = [](int w) { return w >= 1 && w <= 16; };
            auto fmt_link = [&](int gen, int width, const std::string& speed) -> std::string {
                if (!valid_gen(gen) && !valid_width(width)) return "—";
                std::string s;
                if (valid_gen(gen)) s = "Gen" + std::to_string(gen);
                if (valid_width(width)) s += (s.empty() ? "" : " ") + std::string("x") + std::to_string(width);
                if (!speed.empty() && speed != "Unknown") s += " (" + speed + ")";
                return s;
            };
            spec_row("PCIe link", fmt_link(g.pcie_gen_current, g.pcie_width_current, g.link_speed_string));
            spec_row("PCIe max", fmt_link(g.pcie_gen_max, g.pcie_width_max, g.max_link_speed_string));
            if (!g.pci_slot.empty()) spec_row("PCI slot", g.pci_slot);

            if (g.vram_total_bytes > 0) {
                spec_row("Dedicated VRAM", fmt_bytes(g.vram_used_bytes) + " / " + fmt_bytes(g.vram_total_bytes));
            }
            if (g.temperature_celsius) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.0f °C", *g.temperature_celsius);
                // An integrated GPU without its own hwmon falls back to the CPU
                // package sensor, so label it as such rather than "GPU temp".
                spec_row(g.hwmon_path.empty() ? "Package temperature" : "Temperature", buf);
            }
            if (g.fan_rpm > 0) spec_row("Fan", std::to_string(g.fan_rpm) + " RPM");
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// Processes page
// ---------------------------------------------------------------------------

enum ProcCol { ColName = 0, ColPid, ColUser, ColCpu, ColMem, ColPriority, ColCmd, ColCount };

// User name lookup, cached.
const std::map<uid_t, std::string>& uid_names() {
    static std::map<uid_t, std::string> m;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::ifstream f("/etc/passwd");
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream ss(line);
            std::string name, passwd;
            uid_t uid = 0;
            if (std::getline(ss, name, ':') && std::getline(ss, passwd, ':') && (ss >> uid)) m[uid] = name;
        }
    }
    return m;
}

std::string user_name(uid_t uid) {
    const auto& m = uid_names();
    auto it = m.find(uid);
    return it == m.end() ? std::to_string(uid) : it->second;
}

bool process_less(const procnet::ProcessInfo& a, const procnet::ProcessInfo& b, int col) {
    switch (col) {
        case ColName:     return a.name < b.name;
        case ColPid:      return a.pid < b.pid;
        case ColUser:     return a.uid < b.uid;
        case ColCpu:      return a.cpu_percent < b.cpu_percent;
        case ColMem:      return a.rss_pages < b.rss_pages;
        case ColPriority: return a.nice < b.nice;
        case ColCmd:      return a.cmdline < b.cmdline;
        default:          return a.pid < b.pid;
    }
}

// Executable path for "Open file location".
std::string exe_path_of(int pid) {
    char buf[PATH_MAX];
    std::string link = "/proc/" + std::to_string(pid) + "/exe";
    ssize_t n = readlink(link.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    return buf;
}

void draw_processes_page(AppState& st) {
    // Toolbar
    ImGui::BeginChild("proc_toolbar", ImVec2(0, 40), ImGuiChildFlags_None);
    {
        ImGui::SetNextItemWidth(320);
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s", st.search.c_str());
        if (ImGui::InputTextWithHint("##search", "Search processes…", buf, sizeof(buf))) st.search = buf;

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::Text("%zu processes", st.procs.size());
        ImGui::PopStyleColor();

        if (!st.status_msg.empty() && st.now - st.status_time < 4.0) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.80f, 0.55f, 1.0f));
            ImGui::Text("  %s", st.status_msg.c_str());
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // Filtered + sorted view over st.procs
    std::vector<const procnet::ProcessInfo*> view;
    view.reserve(st.procs.size());
    std::string needle = lower(st.search);
    for (const auto& p : st.procs) {
        if (!needle.empty()) {
            std::string hay = lower(p.name + " " + p.cmdline + " " + user_name(p.uid) + " " + std::to_string(p.pid));
            if (hay.find(needle) == std::string::npos) continue;
        }
        view.push_back(&p);
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Sortable |
                                  ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings;

    if (ImGui::BeginTable("proc_table", ColCount, flags, ImVec2(0, 0))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 220);
        ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 70);
        ImGui::TableSetupColumn("User", ImGuiTableColumnFlags_WidthFixed, 110);
        ImGui::TableSetupColumn("CPU", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 70);
        ImGui::TableSetupColumn("Memory", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 100);
        ImGui::TableSetupColumn("Priority", ImGuiTableColumnFlags_WidthFixed, 80);
        ImGui::TableSetupColumn("Command line", ImGuiTableColumnFlags_WidthStretch, 300);
        ImGui::TableHeadersRow();

        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
            if (specs->SpecsCount > 0) {
                st.sort_col = specs->Specs[0].ColumnIndex;
                st.sort_desc = specs->Specs[0].SortDirection == ImGuiSortDirection_Descending;
                specs->SpecsDirty = false;
            }
        }
        std::stable_sort(view.begin(), view.end(), [&](const auto* a, const auto* b) {
            return st.sort_desc ? process_less(*b, *a, st.sort_col) : process_less(*a, *b, st.sort_col);
        });

        for (const procnet::ProcessInfo* pp : view) {
            const procnet::ProcessInfo& p = *pp;
            ImGui::PushID(p.pid);
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            bool selected = st.selected_pid == p.pid;
            if (ImGui::Selectable(p.name.c_str(), selected,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                st.selected_pid = p.pid;

            if (ImGui::BeginPopupContextItem("proc_ctx")) {
                if (ImGui::BeginMenu("Set priority")) {
                    static const std::pair<const char*, int> levels[] = {
                        {"Realtime", -20}, {"High", -10}, {"Above normal", -5},
                        {"Normal", 0},     {"Below normal", 5}, {"Low", 10},
                    };
                    for (const auto& lv : levels) {
                        if (ImGui::MenuItem(lv.first, nullptr, p.nice == lv.second)) {
                            auto r = procnet::renice_process(p.pid, lv.second, procnet::Roots{});
                            st.status_msg = r.ok() ? ("Priority set for PID " + std::to_string(p.pid))
                                                   : ("Failed: " + r.message);
                            st.status_time = st.now;
                        }
                    }
                    ImGui::EndMenu();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Open file location")) {
                    std::string exe = exe_path_of(p.pid);
                    if (exe.empty()) {
                        st.status_msg = "No executable path for PID " + std::to_string(p.pid);
                    } else {
                        // Open the containing directory (not the executable
                        // itself) and keep the UI thread non-blocking.
                        auto slash = exe.rfind('/');
                        std::string directory = slash == std::string::npos ? "." :
                                                (slash == 0 ? "/" : exe.substr(0, slash));
                        pid_t child = fork();
                        if (child == 0) {
                            setsid();
                            execlp("xdg-open", "xdg-open", directory.c_str(), static_cast<char*>(nullptr));
                            _exit(127);
                        }
                        st.status_msg = child > 0 ? "Opened location for PID " + std::to_string(p.pid)
                                                  : "Could not launch file manager";
                    }
                    st.status_time = st.now;
                }
                ImGui::Separator();
                if (ImGui::MenuItem("End task", "Del")) {
                    auto r = procnet::terminate_process(p.pid, procnet::Roots{});
                    st.status_msg = r.ok() ? ("Ended PID " + std::to_string(p.pid)) : ("Failed: " + r.message);
                    st.status_time = st.now;
                    if (r.ok()) st.selected_pid = -1;
                }
                ImGui::EndPopup();
            }

            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%d", p.pid);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(user_name(p.uid).c_str());
            ImGui::TableSetColumnIndex(3);
            if (p.cpu_percent >= 0.05) ImGui::Text("%.1f%%", p.cpu_percent);
            else ImGui::TextDisabled("0%%");
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(fmt_bytes(p.rss_pages * static_cast<uint64_t>(sysconf(_SC_PAGESIZE))).c_str());
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%d", p.nice);
            ImGui::TableSetColumnIndex(6);
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextUnformatted(p.cmdline.c_str());
            ImGui::PopStyleColor();

            ImGui::PopID();
        }

        ImGui::EndTable();
    }

    if (st.selected_pid > 0 && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        auto r = procnet::terminate_process(st.selected_pid, procnet::Roots{});
        st.status_msg = r.ok() ? ("Ended PID " + std::to_string(st.selected_pid)) : ("Failed: " + r.message);
        st.status_time = st.now;
        if (r.ok()) st.selected_pid = -1;
    }
}

// ---------------------------------------------------------------------------
// Sidebar
// ---------------------------------------------------------------------------

void draw_sidebar(AppState& st, float width) {
    ImGui::BeginChild("sidebar", ImVec2(width, 0), ImGuiChildFlags_None);
    {
        ImGui::PushStyleColor(ImGuiCol_Text, kBright);
        ImGui::TextUnformatted("Task Manager");
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted("Performance");
        ImGui::PopStyleColor();
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        struct Entry { Page page; std::string label; std::string sub; };
        std::vector<Entry> entries;
        entries.push_back({Page::Cpu, "CPU", fmt_pct(st.cpu_util) + " " + fmt_ghz(st.current_mhz)});
        entries.push_back({Page::Memory, "Memory", fmt_bytes(st.mem.used_kb() * 1024ull)});
        if (!st.disks.empty()) {
            const auto& d = st.disks[st.selected_disk];
            entries.push_back({Page::Disk, "Disk 0 (" + d.name + ")", fmt_pct(d.active)});
        } else {
            entries.push_back({Page::Disk, "Disk 0", "—"});
        }
        if (!st.gpus.empty()) {
            entries.push_back({Page::Gpu, "GPU 0", fmt_pct(st.gpus[st.selected_gpu].util)});
        } else {
            entries.push_back({Page::Gpu, "GPU 0", "—"});
        }

        for (const auto& e : entries) {
            bool selected = st.page == e.page;
            ImGui::PushID(e.label.c_str());
            ImVec2 p = ImGui::GetCursorScreenPos();
            const float row_h = 52.0f;
            ImVec2 avail = ImVec2(ImGui::GetContentRegionAvail().x, row_h);

            if (selected)
                ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + avail.x, p.y + row_h),
                                                          IM_COL32(58, 90, 140, 120), 6.0f);
            if (ImGui::InvisibleButton("##row", avail)) st.page = e.page;
            bool hovered = ImGui::IsItemHovered();
            if (hovered && !selected)
                ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + avail.x, p.y + row_h),
                                                          IM_COL32(255, 255, 255, 16), 6.0f);

            ImGui::SetCursorScreenPos(ImVec2(p.x + 10, p.y + 7));
            ImGui::PushStyleColor(ImGuiCol_Text, kBright);
            ImGui::TextUnformatted(e.label.c_str());
            ImGui::PopStyleColor();
            ImGui::SetCursorScreenPos(ImVec2(p.x + 10, p.y + 27));
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextUnformatted(e.sub.c_str());
            ImGui::PopStyleColor();
            ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + row_h + 6));
            ImGui::PopID();
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        {
            bool selected = st.page == Page::Processes;
            ImVec2 p = ImGui::GetCursorScreenPos();
            const float row_h = 44.0f;
            ImVec2 avail = ImVec2(ImGui::GetContentRegionAvail().x, row_h);
            if (selected)
                ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + avail.x, p.y + row_h),
                                                          IM_COL32(58, 90, 140, 120), 6.0f);
            if (ImGui::InvisibleButton("##procs", avail)) st.page = Page::Processes;
            if (ImGui::IsItemHovered() && !selected)
                ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + avail.x, p.y + row_h),
                                                          IM_COL32(255, 255, 255, 16), 6.0f);
            ImGui::SetCursorScreenPos(ImVec2(p.x + 10, p.y + 12));
            ImGui::PushStyleColor(ImGuiCol_Text, kBright);
            ImGui::Text("Processes (%zu)", st.procs.size());
            ImGui::PopStyleColor();
            ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + row_h + 6));
        }
    }
    ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// Main window
// ---------------------------------------------------------------------------

void draw_main_window(AppState& st) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    const ImGuiWindowFlags win_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                                       ImGuiWindowFlags_NoScrollbar;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##main", nullptr, win_flags);
    ImGui::PopStyleVar();

    const float sidebar_w = 240.0f;
    draw_sidebar(st, sidebar_w);

    ImGui::SameLine(0, 0);
    ImGui::BeginChild("content", ImVec2(0, 0), ImGuiChildFlags_None);
    {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
        ImGui::BeginChild("content_inner", ImVec2(0, 0), ImGuiChildFlags_None);
        ImGui::PopStyleVar();

        switch (st.page) {
            case Page::Cpu:       draw_cpu_page(st); break;
            case Page::Memory:    draw_memory_page(st); break;
            case Page::Disk:      draw_disk_page(st); break;
            case Page::Gpu:       draw_gpu_page(st); break;
            case Page::Processes: draw_processes_page(st); break;
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();

    ImGui::End();
}

} // namespace

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    bool headless = false;
    double interval_seconds = 1.0;
    auto usage = [] {
        std::cout << "Usage: lswtm [--headless] [--interval SEC] [--help]\n"
                     "  --headless       Print one JSON host snapshot and exit\n"
                     "  --interval SEC   Delay between samples in headless mode (default 1)\n"
                     "  --help           Show this help\n";
    };
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") { usage(); return 0; }
        if (arg == "--headless") { headless = true; continue; }
        if (arg == "--interval" || arg == "-i") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "lswtm: missing value for %s\n", arg.c_str());
                return 2;
            }
            char* end = nullptr;
            errno = 0;
            interval_seconds = std::strtod(argv[++i], &end);
            if (errno || end == argv[i] || *end != '\0' || !std::isfinite(interval_seconds) || interval_seconds < 0.0) {
                std::fprintf(stderr, "lswtm: interval must be a finite non-negative number\n");
                return 2;
            }
            continue;
        }
        std::fprintf(stderr, "lswtm: unknown option: %s\n", arg.c_str());
        usage();
        return 2;
    }
    if (headless) {
        try {
            std::cout << lswtm::host_snapshot_json(interval_seconds) << '\n';
            return std::cout ? 0 : 1;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "lswtm: snapshot failed: %s\n", e.what());
            return 1;
        }
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    SDL_Window* window = SDL_CreateWindow("Task Manager", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                          1280, 820,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_GLContext gl_context = SDL_GL_CreateContext(window);
    if (!gl_context) {
        std::fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_MakeCurrent(window, gl_context);
    SDL_GL_SetSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    // Use a system TTF with broad Unicode coverage (em dash, degree sign,
    // middle dot) instead of ImGui's limited built-in bitmap font.
    const char* font_paths[] = {
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
    };
    ImFont* font = nullptr;
    for (const char* path : font_paths) {
        if (FILE* f = std::fopen(path, "rb")) {
            std::fclose(f);
            font = io.Fonts->AddFontFromFileTTF(path, 16.0f);
            if (font) break;
        }
    }
    if (!font) io.Fonts->AddFontDefault();

    apply_dark_theme();
    ImGui::GetStyle().ScaleAllSizes(1.0f); // keep sizing explicit and DPI-neutral.

    ImGui_ImplSDL2_InitForOpenGL(window, gl_context);
    ImGui_ImplOpenGL3_Init("#version 330 core");

    auto* st = new AppState();
    refresh_static_hardware(*st);
    refresh_gpus(*st);
    refresh_disks(*st);

    // Optional start page: LSWTM_PAGE=cpu|memory|disk|gpu|processes
    if (const char* pg = std::getenv("LSWTM_PAGE")) {
        std::string p = lower(pg);
        if (p == "memory") st->page = Page::Memory;
        else if (p == "disk") st->page = Page::Disk;
        else if (p == "gpu") st->page = Page::Gpu;
        else if (p == "processes") st->page = Page::Processes;
    }

    auto now_seconds = []() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    st->last_sample = now_seconds();
    st->now = st->last_sample;

    bool first = true;
    bool running = true;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_QUIT) running = false;
            if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE &&
                event.window.windowID == SDL_GetWindowID(window))
                running = false;
        }

        st->now = now_seconds();
        if (st->now - st->last_sample >= 0.5) {
            take_sample(*st, first);
            first = false;
            st->last_sample = st->now;
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();

        draw_main_window(*st);

        ImGui::Render();
        int w, h;
        SDL_GetWindowSize(window, &w, &h);
        glViewport(0, 0, w, h);
        glClearColor(0.078f, 0.086f, 0.102f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    SDL_GL_DeleteContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    delete st;
    return 0;
}
