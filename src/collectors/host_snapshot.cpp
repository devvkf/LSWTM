#include "host_snapshot.hpp"

#include <chrono>
#include <iomanip>
#include <sstream>
#include <thread>

namespace lswtm {
namespace {

std::string json_escape(const std::string& value) {
    std::ostringstream out;
    for (unsigned char c : value) {
        switch (c) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\b': out << "\\b"; break;
            case '\f': out << "\\f"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default:
                if (c < 0x20) {
                    constexpr char hex[] = "0123456789abcdef";
                    out << "\\u00" << hex[c >> 4] << hex[c & 0x0f];
                } else out << static_cast<char>(c);
        }
    }
    return out.str();
}

void key_string(std::ostream& out, const char* key, const std::string& value) {
    out << '"' << key << "\":\"" << json_escape(value) << '"';
}

template <typename T>
void key_number(std::ostream& out, const char* key, T value) {
    out << '"' << key << "\":" << value;
}

void emit_snapshot(std::ostream& out, const procnet::Collector::Snapshot& s,
                   const gpu_cpu::CpuCollection& cpu, const std::vector<gpu_cpu::GpuInfo>& gpus) {
    out << "{\"cpu\":{";
    key_string(out, "model", cpu.model_name);
    out << ','; key_string(out, "vendor", cpu.vendor_id);
    out << ','; key_number(out, "logical_count", cpu.logical_count);
    out << ','; key_number(out, "physical_cores", cpu.physical_cores);
    out << ','; key_number(out, "usage_percent", s.cpu_busy_percent);
    out << "},\"memory\":{";
    key_number(out, "total_kb", s.mem.mem_total_kb);
    out << ','; key_number(out, "used_kb", s.mem.used_kb());
    out << ','; key_number(out, "available_kb", s.mem.mem_available_kb);
    out << ','; key_number(out, "used_percent", s.mem.used_percent());
    out << ','; key_number(out, "swap_total_kb", s.mem.swap_total_kb);
    out << ','; key_number(out, "swap_used_kb", s.mem.swap_used_kb());
    out << "},\"gpus\":[";
    for (size_t i = 0; i < gpus.size(); ++i) {
        if (i) out << ',';
        out << gpu_cpu::to_json(gpus[i]);
    }
    out << "],\"disks\":[";
    for (size_t i = 0; i < s.disks.size(); ++i) {
        const auto& d = s.disks[i];
        if (i) out << ',';
        out << '{'; key_string(out, "name", d.name);
        out << ','; key_string(out, "model", d.model);
        out << ','; key_string(out, "transport", d.transport);
        out << ','; key_number(out, "size_bytes", d.size_bytes);
        out << ','; key_number(out, "read_bytes_per_sec", d.read_bytes_per_sec);
        out << ','; key_number(out, "write_bytes_per_sec", d.write_bytes_per_sec);
        out << ','; key_number(out, "util_percent", d.util_percent);
        out << '}';
    }
    out << "],\"network\":[";
    for (size_t i = 0; i < s.net.size(); ++i) {
        const auto& n = s.net[i];
        if (i) out << ',';
        out << '{'; key_string(out, "name", n.name);
        out << ','; key_string(out, "state", n.operstate);
        out << ','; key_number(out, "rx_bytes", n.rx_bytes);
        out << ','; key_number(out, "tx_bytes", n.tx_bytes);
        out << ','; key_number(out, "rx_bytes_per_sec", n.rx_bytes_per_sec);
        out << ','; key_number(out, "tx_bytes_per_sec", n.tx_bytes_per_sec);
        out << '}';
    }
    out << "],\"processes\":[";
    for (size_t i = 0; i < s.processes.size(); ++i) {
        const auto& p = s.processes[i];
        if (i) out << ',';
        out << '{'; key_number(out, "pid", p.pid);
        out << ','; key_number(out, "ppid", p.ppid);
        out << ','; key_string(out, "name", p.name);
        out << ','; key_string(out, "command", p.cmdline);
        out << ','; key_number(out, "uid", p.uid);
        out << ','; key_number(out, "cpu_percent", p.cpu_percent);
        out << ','; key_number(out, "rss_kb", p.vm_rss_kb);
        out << ','; key_number(out, "threads", p.threads);
        out << '}';
    }
    out << "]}";
}

} // namespace

std::string host_snapshot_json(double interval_seconds) {
    procnet::Collector collector;
    auto first = collector.sample(false);
    if (interval_seconds > 0.0)
        std::this_thread::sleep_for(std::chrono::duration<double>(interval_seconds));
    auto second = collector.sample(false);
    auto hw = gpu_cpu::Snapshot::collect();

    std::ostringstream out;
    out << std::setprecision(8);
    emit_snapshot(out, second, hw.cpu, hw.gpus);
    const std::string json = out.str();
    return "{\"sample_interval_seconds\":" + std::to_string(second.interval_s) + "," + json.substr(1);
    return out.str();
}

} // namespace lswtm
