// system_metrics.h - 系统级指标（CPU/内存/磁盘IO/GPU/网络）周期采集
#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <windows.h>
#include <pdh.h>

#include "config.h"
#include "writer.h"
#include "pdh_util.h"

class SystemMetricsCollector {
public:
    // 初始化（枚举磁盘/GPU/网络实例、建表头、预热 PDH）。
    // 返回 false 表示关键计数器不可用（磁盘枚举失败）。
    bool init(const Config& cfg, const std::string& filePath, std::string& err);

    // 采集一次并写入一行。start100ns 为工具启动时间戳。
    void sample(uint64_t start100ns);

    // 最近一次采样的最大磁盘队列长度（供突发采样判断）。
    double lastMaxDiskQueueLength() const { return last_max_queue_; }
    // 整个会话的磁盘队列长度峰值（供退出摘要）。
    double peakDiskQueue() const { return peak_disk_queue_; }

    void shutdown();
    void flush() { writer_.flush(); }

private:
    struct DiskCounter {
        std::wstring instance;
        PDH_HCOUNTER read_bps = nullptr;
        PDH_HCOUNTER write_bps = nullptr;
        PDH_HCOUNTER queue_len = nullptr;
        PDH_HCOUNTER active_pct = nullptr;
        PDH_HCOUNTER avg_read_sec = nullptr;   // Avg. Disk sec/Read
        PDH_HCOUNTER avg_write_sec = nullptr;  // Avg. Disk sec/Write
    };
    struct GpuCounter {
        std::wstring instance;
        PDH_HCOUNTER util = nullptr;
    };
    struct NetCounter {
        std::wstring instance;
        PDH_HCOUNTER bytes = nullptr;
    };

    CsvWriter writer_;
    bool gpu_enabled_ = false;
    bool net_enabled_ = false;

    PdhQueryGuard pdh_;
    std::vector<DiskCounter> disks_;
    std::vector<GpuCounter> gpus_;
    std::vector<NetCounter> nets_;

    // CPU（GetSystemTimes）
    uint64_t prev_idle_ = 0, prev_kernel_ = 0, prev_user_ = 0;
    bool cpu_primed_ = false;

    // DPC/ISR/上下文切换（PDH，尽力而为）
    PDH_HCOUNTER cpu_dpc_pct_ = nullptr;       // \% DPC Time
    PDH_HCOUNTER cpu_interrupt_pct_ = nullptr; // \% Interrupt Time
    PDH_HCOUNTER ctx_switches_ = nullptr;      // Context Switches/sec
    bool have_dpc_ = false;
    bool have_interrupt_ = false;
    bool have_ctx_ = false;
    bool have_disk_avg_ = false;

    double last_max_queue_ = 0.0;
    double peak_disk_queue_ = 0.0;
};
