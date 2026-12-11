// system_metrics.cpp - 系统级指标采集实现
#include "system_metrics.h"

#include <cstdio>
#include <algorithm>

#include "util.h"

namespace {

inline uint64_t ft2u(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

inline std::string dstr(double v, const char* fmt = "%.2f") {
    char buf[64];
    std::snprintf(buf, sizeof(buf), fmt, v);
    return std::string(buf);
}

} // namespace

bool SystemMetricsCollector::init(const Config& cfg, const std::string& filePath, std::string& err) {
    err.clear();

    if (!pdh_.init()) {
        err = "PdhOpenQuery 失败";
        return false;
    }

    // ---- 磁盘 ----
    std::vector<std::wstring> diskInstances = pdhEnumInstances(L"PhysicalDisk");
    for (const auto& inst : diskInstances) {
        if (inst == L"_Total") continue;
        DiskCounter d;
        d.instance = inst;
        bool any = false;
        any |= pdh_.addCounter(L"\\PhysicalDisk(" + inst + L")\\Disk Read Bytes/sec", &d.read_bps);
        any |= pdh_.addCounter(L"\\PhysicalDisk(" + inst + L")\\Disk Write Bytes/sec", &d.write_bps);
        any |= pdh_.addCounter(L"\\PhysicalDisk(" + inst + L")\\Current Disk Queue Length", &d.queue_len);
        any |= pdh_.addCounter(L"\\PhysicalDisk(" + inst + L")\\% Disk Time", &d.active_pct);
        bool aRead  = pdh_.addCounter(L"\\PhysicalDisk(" + inst + L")\\Avg. Disk sec/Read", &d.avg_read_sec);
        bool aWrite = pdh_.addCounter(L"\\PhysicalDisk(" + inst + L")\\Avg. Disk sec/Write", &d.avg_write_sec);
        if (aRead || aWrite) have_disk_avg_ = true;
        if (any) disks_.push_back(d);
    }
    // 磁盘计数器缺失时**不**整体失败：仍记录 CPU/内存/GPU/网络。
    // （精简版系统可能缺 PhysicalDisk 计数器，若因此丢弃全部系统指标不可接受。）
    if (disks_.empty()) {
        err = "未枚举到 PhysicalDisk 性能计数器（磁盘指标缺失，其余继续采集）";
    }

    // ---- DPC / ISR / 上下文切换（尽力而为，驱动级抖动排查）----
    have_dpc_       = pdh_.addCounter(L"\\Processor(_Total)\\% DPC Time", &cpu_dpc_pct_);
    have_interrupt_ = pdh_.addCounter(L"\\Processor(_Total)\\% Interrupt Time", &cpu_interrupt_pct_);
    have_ctx_       = pdh_.addCounter(L"\\System\\Context Switches/sec", &ctx_switches_);

    // ---- GPU（尽力而为）----
    if (cfg.enable_gpu) {
        for (const auto& inst : pdhEnumInstances(L"GPU Engine")) {
            if (inst.find(L"engtype_3D") == std::wstring::npos &&
                inst.find(L"engtype_Graphics") == std::wstring::npos) {
                continue;
            }
            GpuCounter g;
            g.instance = inst;
            if (pdh_.addCounter(L"\\GPU Engine(" + inst + L")\\Utilization Percentage", &g.util)) {
                gpus_.push_back(g);
            }
        }
        gpu_enabled_ = !gpus_.empty();
    }

    // ---- 网络（尽力而为）----
    if (cfg.enable_network) {
        for (const auto& inst : pdhEnumInstances(L"Network Interface")) {
            if (inst == L"_Total") continue;
            NetCounter n;
            n.instance = inst;
            if (pdh_.addCounter(L"\\Network Interface(" + inst + L")\\Bytes Total/sec", &n.bytes)) {
                nets_.push_back(n);
            }
        }
        net_enabled_ = !nets_.empty();
    }

    // ---- 表头 ----
    std::vector<std::string> header = { "elapsed_ms", "wallclock", "cpu_total_pct",
                                        "mem_avail_mb", "mem_committed_mb", "mem_commit_limit_mb" };
    if (have_dpc_) header.push_back("cpu_dpc_pct");
    if (have_interrupt_) header.push_back("cpu_interrupt_pct");
    if (have_ctx_) header.push_back("ctx_switches_per_sec");
    for (size_t i = 0; i < disks_.size(); ++i) {
        std::string d = "disk" + std::to_string(i);
        header.push_back(d + "_read_bps");
        header.push_back(d + "_write_bps");
        header.push_back(d + "_queue_len");
        header.push_back(d + "_active_pct");
        if (have_disk_avg_) {
            header.push_back(d + "_avg_read_ms");
            header.push_back(d + "_avg_write_ms");
        }
    }
    if (gpu_enabled_) header.push_back("gpu_3d_max_pct");
    if (net_enabled_) header.push_back("net_total_bps");

    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }

    // 预热：第一次 collect 建立基线，后续 collect 计算区间速率
    pdh_.collect();
    return true;
}

void SystemMetricsCollector::sample(uint64_t start100ns) {
    uint64_t now = util::nowFileTime100ns();

    pdh_.collect();

    std::vector<std::string> cells;
    cells.push_back(std::to_string(util::elapsedMs(now, start100ns)));
    cells.push_back(util::formatWallclock(now));

    // ---- CPU ----
    double cpuPct = 0.0;
    FILETIME idle, kernel, user;
    if (GetSystemTimes(&idle, &kernel, &user)) {
        uint64_t i = ft2u(idle), k = ft2u(kernel), u = ft2u(user);
        if (cpu_primed_) {
            uint64_t di = i - prev_idle_;
            uint64_t dk = k - prev_kernel_;
            uint64_t du = u - prev_user_;
            uint64_t total = dk + du;
            if (total > 0) {
                uint64_t busy = (total > di) ? (total - di) : 0;
                cpuPct = (double)busy * 100.0 / (double)total;
            }
        }
        prev_idle_ = i; prev_kernel_ = k; prev_user_ = u;
        cpu_primed_ = true;
    }
    cells.push_back(dstr(cpuPct));

    // ---- 内存 ----
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        cells.push_back(dstr((double)ms.ullAvailPhys / 1048576.0));
        cells.push_back(dstr((double)(ms.ullTotalPageFile - ms.ullAvailPageFile) / 1048576.0));
        cells.push_back(dstr((double)ms.ullTotalPageFile / 1048576.0));
    } else {
        cells.push_back("0"); cells.push_back("0"); cells.push_back("0");
    }

    // ---- DPC / ISR / 上下文切换 ----
    if (have_dpc_) cells.push_back(dstr(cpu_dpc_pct_ ? pdh_.getValue(cpu_dpc_pct_) : 0.0, "%.3f"));
    if (have_interrupt_) cells.push_back(dstr(cpu_interrupt_pct_ ? pdh_.getValue(cpu_interrupt_pct_) : 0.0, "%.3f"));
    if (have_ctx_) cells.push_back(dstr(ctx_switches_ ? pdh_.getValue(ctx_switches_) : 0.0, "%.1f"));

    // ---- 磁盘 ----
    last_max_queue_ = 0.0;
    for (auto& d : disks_) {
        double rb = d.read_bps  ? pdh_.getValue(d.read_bps)  : 0.0;
        double wb = d.write_bps ? pdh_.getValue(d.write_bps) : 0.0;
        double ql = d.queue_len ? pdh_.getValue(d.queue_len) : 0.0;
        double ap = d.active_pct ? pdh_.getValue(d.active_pct) : 0.0;
        last_max_queue_ = std::max(last_max_queue_, ql);
        peak_disk_queue_ = std::max(peak_disk_queue_, ql);
        cells.push_back(dstr(rb, "%.1f"));
        cells.push_back(dstr(wb, "%.1f"));
        cells.push_back(dstr(ql, "%.3f"));
        cells.push_back(dstr(ap, "%.2f"));
        if (have_disk_avg_) {
            // Avg. Disk sec/Read 返回秒，转毫秒更直观
            double ar = d.avg_read_sec  ? pdh_.getValue(d.avg_read_sec) : 0.0;
            double aw = d.avg_write_sec ? pdh_.getValue(d.avg_write_sec) : 0.0;
            cells.push_back(dstr(ar * 1000.0, "%.3f"));
            cells.push_back(dstr(aw * 1000.0, "%.3f"));
        }
    }

    // ---- GPU ----
    if (gpu_enabled_) {
        double mx = 0.0;
        for (auto& g : gpus_) {
            if (g.util) mx = std::max(mx, pdh_.getValue(g.util));
        }
        cells.push_back(dstr(mx));
    }

    // ---- 网络 ----
    if (net_enabled_) {
        double total = 0.0;
        for (auto& n : nets_) {
            if (n.bytes) total += pdh_.getValue(n.bytes);
        }
        cells.push_back(dstr(total, "%.1f"));
    }

    writer_.writeRow(cells);
}

void SystemMetricsCollector::shutdown() {
    pdh_.close();
    writer_.close();
}
