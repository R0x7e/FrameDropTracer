// process_metrics.h - 进程级指标（per-PID CPU/内存/磁盘IO）周期采集
#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <cstdint>
#include <windows.h>
#include <tlhelp32.h>

#include "config.h"
#include "writer.h"
#include "process_name_cache.h"

class ProcessMetricsCollector {
public:
    bool init(const Config& cfg, const std::string& filePath,
              ProcessNameCache* nameCache, std::string& err);
    void sample(uint64_t start100ns);
    void shutdown();
    void flush() { writer_.flush(); }

    // 供退出摘要：整个会话的 IO/CPU 峰值进程
    const std::string& topIoProcess() const { return top_io_name_; }
    double topIoMbps() const { return top_io_mbps_; }
    const std::string& topCpuProcess() const { return top_cpu_name_; }
    double topCpuPct() const { return top_cpu_pct_; }

private:
    struct Prev {
        uint64_t create_time = 0;   // FILETIME
        uint64_t kernel_time = 0;   // 100ns
        uint64_t user_time = 0;     // 100ns
        uint64_t read_bytes = 0;
        uint64_t write_bytes = 0;
        uint64_t page_fault_count = 0;
    };

    Config cfg_;
    CsvWriter writer_;
    ProcessNameCache* name_cache_ = nullptr;
    std::unordered_map<uint32_t, Prev> prev_;
    std::vector<std::string> focus_;   // 小写
    uint32_t num_cores_ = 1;
    uint64_t last_wall_ = 0;           // 上一次采样的墙钟时间（100ns）
    uint32_t self_pid_ = 0;            // 工具自身 PID（摘要中排除）

    std::string top_io_name_;
    double top_io_mbps_ = 0.0;
    std::string top_cpu_name_;
    double top_cpu_pct_ = 0.0;
};
