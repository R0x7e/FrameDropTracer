// system_info.h - 一次性静态系统信息采集（WMI）
#pragma once

#include <string>
#include <vector>

struct GpuInfo {
    std::string name;
    std::string driver_version;
    std::string adapter_ram;
};

struct DiskInfo {
    std::string model;
    std::string media_type;   // 判定 SSD/HDD 的关键
    std::string size_bytes;
    std::string interface_type;
};

struct SystemInfo {
    std::string os_caption;
    std::string os_version;
    std::string os_build;
    std::string cpu_name;
    std::string cpu_cores;      // 物理核
    std::string cpu_logical;    // 逻辑核
    std::string cpu_max_mhz;
    std::string total_ram_bytes;
    std::string computer_model;
    std::vector<GpuInfo> gpus;
    std::vector<DiskInfo> disks;
    bool ok = false;
    std::string error;
};

// 采集并填充；返回是否成功（部分字段失败不影响整体）。
bool collectSystemInfo(SystemInfo& info);
