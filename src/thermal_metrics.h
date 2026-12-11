// thermal_metrics.h - 散热/频率/显存采集（识别散热降频与功耗墙）
#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <windows.h>
#include <pdh.h>
#include <wbemidl.h>

#include "writer.h"
#include "pdh_util.h"

// NVML 最小声明（动态加载 nvml.dll，避免链接期依赖，仅 NVIDIA 可用）
typedef void* nvmlDevice_t;
typedef int   nvmlReturn_t;

typedef nvmlReturn_t (*PFN_nvmlInit)(void);
typedef nvmlReturn_t (*PFN_nvmlShutdown)(void);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetCount)(unsigned int*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetHandleByIndex)(unsigned int, nvmlDevice_t*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetTemperature)(nvmlDevice_t, int, unsigned int*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetClockInfo)(nvmlDevice_t, int, unsigned int*);

class ThermalMetricsCollector {
public:
    bool init(const std::string& filePath, std::string& err);
    void sample(uint64_t start100ns);
    void shutdown();
    void flush() { writer_.flush(); }

    // 供退出摘要
    double minCpuPerf() const { return min_cpu_perf_; }   // 999 = 无数据
    double maxCpuTemp() const { return max_cpu_temp_; }   // 0 = 无数据
    double maxGpuTemp() const { return max_gpu_temp_; }   // 0 = 无数据
    double minGpuClock() const { return min_gpu_clock_; } // 999999 = 无数据

private:
    // PDH
    PdhQueryGuard pdh_;
    PDH_HCOUNTER cpu_perf_pct_ = nullptr;              // % Processor Performance（100=全速，<100=降频）
    std::vector<PDH_HCOUNTER> gpu_vram_dedicated_;     // GPU 显存专用占用
    std::vector<PDH_HCOUNTER> gpu_vram_shared_;        // GPU 共享显存占用
    std::vector<PDH_HCOUNTER> gpu_vram_committed_;     // GPU 已提交显存

    // WMI（CPU 温度，MSAcpi 热区，桌面机可能缺失）
    bool wmi_ok_ = false;
    bool com_inited_ = false;
    IWbemLocator* wmi_loc_ = nullptr;
    IWbemServices* wmi_svc_ = nullptr;

    // NVML（GPU 温度/频率，NVIDIA）
    struct NvmlApi {
        PFN_nvmlInit init = nullptr;
        PFN_nvmlShutdown shutdown = nullptr;
        PFN_nvmlDeviceGetCount getCount = nullptr;
        PFN_nvmlDeviceGetHandleByIndex getHandle = nullptr;
        PFN_nvmlDeviceGetTemperature getTemp = nullptr;
        PFN_nvmlDeviceGetClockInfo getClock = nullptr;
    };
    bool nvml_ok_ = false;
    HMODULE nvml_lib_ = nullptr;
    NvmlApi nvml_;
    nvmlDevice_t nvml_dev_ = nullptr;

    CsvWriter writer_;

    double min_cpu_perf_ = 999.0;     // 会话最低 CPU 频率百分比
    double max_cpu_temp_ = 0.0;
    double max_gpu_temp_ = 0.0;
    double min_gpu_clock_ = 999999.0;
};
