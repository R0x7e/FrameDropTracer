// thermal_metrics.cpp - 散热/频率/显存采集实现
#include "thermal_metrics.h"

#include <cstdio>
#include <cstdlib>
#include <algorithm>

#include "util.h"

namespace {

constexpr int NVML_SUCCESS = 0;
constexpr int NVML_TEMPERATURE_GPU = 0;
constexpr int NVML_CLOCK_GRAPHICS = 0;

inline std::string dstr(double v, const char* fmt = "%.1f") {
    char buf[64];
    std::snprintf(buf, sizeof(buf), fmt, v);
    return std::string(buf);
}

inline std::string availStr(double v, bool avail, const char* fmt = "%.1f") {
    if (!avail) return "";
    return dstr(v, fmt);
}

// 从 DLL 解析函数指针，优先带 _v2 后缀的版本，退回不带后缀的版本。
template <typename T>
T resolveNvmlFn(HMODULE lib, const char* nameV2, const char* name) {
    void* p = reinterpret_cast<void*>(GetProcAddress(lib, nameV2));
    if (!p) p = reinterpret_cast<void*>(GetProcAddress(lib, name));
    return reinterpret_cast<T>(p);
}

// ---- WMI CPU 温度 ----
// MSAcpi_ThermalZone.CurrentTemperature 单位为 0.1 开尔文，转摄氏度。
bool queryCpuTempC(IWbemServices* svc, double* outC) {
    if (!svc) return false;
    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = svc->ExecQuery(
        const_cast<BSTR>(L"WQL"), const_cast<BSTR>(L"SELECT CurrentTemperature FROM MSAcpi_ThermalZone"),
        WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en);
    if (FAILED(hr) || !en) return false;

    IWbemClassObject* obj = nullptr;
    ULONG returned = 0;
    double maxC = -9999.0;
    bool got = false;
    while (en->Next(WBEM_INFINITE, 1, &obj, &returned) == S_OK && obj) {
        VARIANT v;
        VariantInit(&v);
        if (obj->Get(const_cast<BSTR>(L"CurrentTemperature"), 0, &v, nullptr, nullptr) == S_OK) {
            VARIANT tmp;
            VariantInit(&tmp);
            if (v.vt == VT_I4 || v.vt == VT_UI4 || v.vt == VT_R8 || v.vt == VT_BSTR) {
                double tenthK = 0.0;
                if (v.vt == VT_BSTR && v.bstrVal) {
                    tenthK = _wtof(v.bstrVal);
                } else if (v.vt == VT_R8) {
                    tenthK = v.dblVal;
                } else if (v.vt == VT_I4) {
                    tenthK = (double)v.lVal;
                } else if (v.vt == VT_UI4) {
                    tenthK = (double)v.ulVal;
                }
                double c = tenthK / 10.0 - 273.15;
                if (c > -100.0 && c < 200.0) {  // 合理范围
                    maxC = std::max(maxC, c);
                    got = true;
                }
            }
            VariantClear(&v);
            VariantClear(&tmp);
        }
        obj->Release();
        obj = nullptr;
    }
    en->Release();
    if (got) { *outC = maxC; return true; }
    return false;
}

} // namespace

bool ThermalMetricsCollector::init(const std::string& filePath, std::string& err) {
    err.clear();

    std::vector<std::string> header = {
        "elapsed_ms", "wallclock",
        "cpu_perf_pct",            // CPU 当前频率占标称百分比（100=全速，<100=降频/功耗墙）
        "cpu_temp_c",              // CPU 温度（WMI 热区，可能缺失）
        "gpu_vram_dedicated_mb",   // GPU 专用显存占用
        "gpu_vram_shared_mb",      // GPU 共享显存占用
        "gpu_vram_committed_mb",   // GPU 已提交显存
        "gpu_temp_c",              // GPU 温度（NVML，仅 NVIDIA）
        "gpu_clock_mhz"            // GPU 图形时钟（NVML，仅 NVIDIA）
    };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }

    // ---- PDH：CPU 频率百分比 + GPU 显存 ----
    if (pdh_.init()) {
        pdh_.addCounter(L"\\Processor Information(_Total)\\% Processor Performance", &cpu_perf_pct_);

        // GPU 显存（尽力而为，Win10+）
        for (const auto& inst : pdhEnumInstances(L"GPU Adapter Memory")) {
            if (inst == L"_Total") continue;
            PDH_HCOUNTER ded = nullptr, shr = nullptr, com = nullptr;
            bool a = pdh_.addCounter(L"\\GPU Adapter Memory(" + inst + L")\\Dedicated Usage", &ded);
            bool b = pdh_.addCounter(L"\\GPU Adapter Memory(" + inst + L")\\Shared Usage", &shr);
            bool c = pdh_.addCounter(L"\\GPU Adapter Memory(" + inst + L")\\Committed Usage", &com);
            if (a || b || c) {
                gpu_vram_dedicated_.push_back(ded);
                gpu_vram_shared_.push_back(shr);
                gpu_vram_committed_.push_back(com);
            }
        }
        pdh_.collect();  // 预热
    }

    // ---- WMI：CPU 温度 ----
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        com_inited_ = true;
    }
    if (com_inited_ || hr == RPC_E_CHANGED_MODE) {
        if (SUCCEEDED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_IWbemLocator, reinterpret_cast<void**>(&wmi_loc_)))) {
            if (SUCCEEDED(wmi_loc_->ConnectServer(const_cast<BSTR>(L"root\\cimv2"), nullptr, nullptr,
                                                  nullptr, 0, nullptr, nullptr, &wmi_svc_))) {
                CoSetProxyBlanket(wmi_svc_, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                                  RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                                  nullptr, EOAC_NONE);
                wmi_ok_ = true;
            }
        }
    }

    // ---- NVML：GPU 温度/频率（NVIDIA，尽力而为）----
    nvml_lib_ = LoadLibraryW(L"nvml.dll");
    if (nvml_lib_) {
        nvml_.init = resolveNvmlFn<PFN_nvmlInit>(nvml_lib_, "nvmlInit_v2", "nvmlInit");
        nvml_.shutdown = resolveNvmlFn<PFN_nvmlShutdown>(nvml_lib_, "nvmlShutdown", "nvmlShutdown");
        nvml_.getCount = resolveNvmlFn<PFN_nvmlDeviceGetCount>(nvml_lib_, "nvmlDeviceGetCount_v2", "nvmlDeviceGetCount");
        nvml_.getHandle = resolveNvmlFn<PFN_nvmlDeviceGetHandleByIndex>(nvml_lib_, "nvmlDeviceGetHandleByIndex_v2", "nvmlDeviceGetHandleByIndex");
        nvml_.getTemp = resolveNvmlFn<PFN_nvmlDeviceGetTemperature>(nvml_lib_, "nvmlDeviceGetTemperature", "nvmlDeviceGetTemperature");
        nvml_.getClock = resolveNvmlFn<PFN_nvmlDeviceGetClockInfo>(nvml_lib_, "nvmlDeviceGetClockInfo", "nvmlDeviceGetClockInfo");

        if (nvml_.init && nvml_.getCount && nvml_.getHandle && nvml_.init() == NVML_SUCCESS) {
            unsigned int count = 0;
            if (nvml_.getCount(&count) == NVML_SUCCESS && count > 0) {
                nvmlDevice_t dev = nullptr;
                if (nvml_.getHandle(0, &dev) == NVML_SUCCESS && dev) {
                    nvml_dev_ = dev;
                    nvml_ok_ = true;
                }
            }
        }
    }

    return true;
}

void ThermalMetricsCollector::sample(uint64_t start100ns) {
    uint64_t now = util::nowFileTime100ns();

    pdh_.collect();

    double cpuPerf = 0.0;
    bool haveCpuPerf = false;
    if (cpu_perf_pct_) {
        cpuPerf = pdh_.getValue(cpu_perf_pct_);
        haveCpuPerf = true;
    }

    // GPU 显存（求和，单位 MB）
    double dedMB = 0.0, shrMB = 0.0, comMB = 0.0;
    bool haveVram = false;
    for (size_t i = 0; i < gpu_vram_dedicated_.size(); ++i) {
        if (gpu_vram_dedicated_[i]) {
            dedMB += pdh_.getValue(gpu_vram_dedicated_[i]) / 1048576.0;
            haveVram = true;
        }
        if (gpu_vram_shared_[i]) {
            shrMB += pdh_.getValue(gpu_vram_shared_[i]) / 1048576.0;
        }
        if (i < gpu_vram_committed_.size() && gpu_vram_committed_[i]) {
            comMB += pdh_.getValue(gpu_vram_committed_[i]) / 1048576.0;
        }
    }

    // CPU 温度
    double cpuTemp = 0.0;
    bool haveCpuTemp = false;
    if (wmi_ok_) {
        haveCpuTemp = queryCpuTempC(wmi_svc_, &cpuTemp);
    }

    // GPU 温度/频率（NVML）
    double gpuTemp = 0.0;
    bool haveGpuTemp = false;
    double gpuClock = 0.0;
    bool haveGpuClock = false;
    if (nvml_ok_ && nvml_.getTemp && nvml_.getClock) {
        unsigned int t = 0, c = 0;
        if (nvml_.getTemp(nvml_dev_, NVML_TEMPERATURE_GPU, &t) == NVML_SUCCESS) {
            gpuTemp = (double)t;
            haveGpuTemp = true;
        }
        if (nvml_.getClock(nvml_dev_, NVML_CLOCK_GRAPHICS, &c) == NVML_SUCCESS) {
            gpuClock = (double)c;
            haveGpuClock = true;
        }
    }

    // 更新会话级统计（供退出摘要）
    if (haveCpuPerf && cpuPerf > 0) min_cpu_perf_ = std::min(min_cpu_perf_, cpuPerf);
    if (haveCpuTemp) max_cpu_temp_ = std::max(max_cpu_temp_, cpuTemp);
    if (haveGpuTemp) max_gpu_temp_ = std::max(max_gpu_temp_, gpuTemp);
    if (haveGpuClock && gpuClock > 0) min_gpu_clock_ = std::min(min_gpu_clock_, gpuClock);

    std::vector<std::string> cells;
    cells.push_back(std::to_string(util::elapsedMs(now, start100ns)));
    cells.push_back(util::formatWallclock(now));
    cells.push_back(availStr(cpuPerf, haveCpuPerf));
    cells.push_back(availStr(cpuTemp, haveCpuTemp));
    cells.push_back(availStr(dedMB, haveVram, "%.0f"));
    cells.push_back(availStr(shrMB, haveVram, "%.0f"));
    cells.push_back(availStr(comMB, haveVram, "%.0f"));
    cells.push_back(availStr(gpuTemp, haveGpuTemp, "%.0f"));
    cells.push_back(availStr(gpuClock, haveGpuClock, "%.0f"));
    writer_.writeRow(cells);
}

void ThermalMetricsCollector::shutdown() {
    if (nvml_ok_ && nvml_.shutdown) nvml_.shutdown();
    nvml_ok_ = false;
    if (nvml_lib_) { FreeLibrary(nvml_lib_); nvml_lib_ = nullptr; }

    if (wmi_svc_) { wmi_svc_->Release(); wmi_svc_ = nullptr; }
    if (wmi_loc_) { wmi_loc_->Release(); wmi_loc_ = nullptr; }
    if (com_inited_) { CoUninitialize(); com_inited_ = false; }

    pdh_.close();
    writer_.close();
}
