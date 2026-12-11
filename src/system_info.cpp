// system_info.cpp - 通过 WMI 采集静态系统信息
#include "system_info.h"

#define _WIN32_DCOM
#include <windows.h>
#include <wbemidl.h>
#include <oleauto.h>
#include <comdef.h>
#include <cstdint>
#include <map>
#include <vector>

#include "util.h"

namespace {

// 将 VARIANT 转为宽字符串（数值也转）。
std::wstring variantToWstr(VARIANT& v) {
    if (v.vt == VT_NULL || v.vt == VT_EMPTY) return L"";
    if (v.vt == VT_BSTR) return v.bstrVal ? std::wstring(v.bstrVal) : L"";
    VARIANT tmp;
    VariantInit(&tmp);
    if (VariantChangeType(&tmp, &v, 0, VT_BSTR) == S_OK && tmp.vt == VT_BSTR && tmp.bstrVal) {
        std::wstring r(tmp.bstrVal);
        VariantClear(&tmp);
        return r;
    }
    VariantClear(&tmp);
    return L"";
}

// 执行 WQL 查询，返回每行 "属性名 -> 值"。
// 返回空 vector 表示查询失败。
std::vector<std::map<std::wstring, std::wstring>> wmiQuery(
        IWbemServices* svc, const std::wstring& wql,
        const std::vector<std::wstring>& props) {
    std::vector<std::map<std::wstring, std::wstring>> rows;

    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = svc->ExecQuery(
        const_cast<BSTR>(L"WQL"), const_cast<BSTR>(wql.c_str()),
        WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
        nullptr, &en);
    if (FAILED(hr) || !en) return rows;

    IWbemClassObject* obj = nullptr;
    ULONG returned = 0;
    while (en->Next(WBEM_INFINITE, 1, &obj, &returned) == S_OK && obj) {
        std::map<std::wstring, std::wstring> row;
        for (const auto& p : props) {
            VARIANT v;
            VariantInit(&v);
            if (obj->Get(const_cast<BSTR>(p.c_str()), 0, &v, nullptr, nullptr) == S_OK) {
                row[p] = variantToWstr(v);
                VariantClear(&v);
            } else {
                row[p] = L"";
            }
        }
        rows.push_back(std::move(row));
        obj->Release();
        obj = nullptr;
    }
    en->Release();
    return rows;
}

std::string firstValue(const std::vector<std::map<std::wstring, std::wstring>>& rows,
                       const std::wstring& prop) {
    if (rows.empty()) return std::string();
    auto it = rows[0].find(prop);
    if (it == rows[0].end()) return std::string();
    return util::w2u8(it->second);
}

} // namespace

bool collectSystemInfo(SystemInfo& info) {
    info.ok = false;
    info.error.clear();

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInited = SUCCEEDED(hr);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        info.error = "CoInitializeEx 失败";
        return false;
    }

    IWbemLocator* loc = nullptr;
    IWbemServices* svc = nullptr;
    do {
        hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IWbemLocator, reinterpret_cast<void**>(&loc));
        if (FAILED(hr) || !loc) { info.error = "CoCreateInstance(IWbemLocator) 失败"; break; }

        hr = loc->ConnectServer(const_cast<BSTR>(L"root\\cimv2"), nullptr, nullptr, nullptr,
                                0, nullptr, nullptr, &svc);
        if (FAILED(hr) || !svc) { info.error = "ConnectServer 失败"; break; }

        hr = CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                               RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                               nullptr, EOAC_NONE);
        if (FAILED(hr)) { info.error = "CoSetProxyBlanket 失败"; break; }

        // OS
        {
            auto rows = wmiQuery(svc, L"SELECT Caption, Version, BuildNumber FROM Win32_OperatingSystem",
                                 { L"Caption", L"Version", L"BuildNumber" });
            info.os_caption = firstValue(rows, L"Caption");
            info.os_version = firstValue(rows, L"Version");
            info.os_build   = firstValue(rows, L"BuildNumber");
        }
        // CPU
        {
            auto rows = wmiQuery(svc, L"SELECT Name, NumberOfCores, NumberOfLogicalProcessors, MaxClockSpeed FROM Win32_Processor",
                                 { L"Name", L"NumberOfCores", L"NumberOfLogicalProcessors", L"MaxClockSpeed" });
            info.cpu_name     = firstValue(rows, L"Name");
            info.cpu_cores    = firstValue(rows, L"NumberOfCores");
            info.cpu_logical  = firstValue(rows, L"NumberOfLogicalProcessors");
            info.cpu_max_mhz  = firstValue(rows, L"MaxClockSpeed");
        }
        // 内存总量
        {
            auto rows = wmiQuery(svc, L"SELECT TotalPhysicalMemory FROM Win32_ComputerSystem",
                                 { L"TotalPhysicalMemory" });
            info.total_ram_bytes = firstValue(rows, L"TotalPhysicalMemory");
        }
        // 电脑型号
        {
            auto rows = wmiQuery(svc, L"SELECT Manufacturer, Model FROM Win32_ComputerSystem",
                                 { L"Manufacturer", L"Model" });
            std::string mfr = firstValue(rows, L"Manufacturer");
            std::string mdl = firstValue(rows, L"Model");
            info.computer_model = (mfr.empty() ? "" : mfr + " ") + mdl;
        }
        // GPU
        {
            auto rows = wmiQuery(svc, L"SELECT Name, DriverVersion, AdapterRAM FROM Win32_VideoController",
                                 { L"Name", L"DriverVersion", L"AdapterRAM" });
            for (auto& r : rows) {
                GpuInfo g;
                g.name           = util::w2u8(r[L"Name"]);
                g.driver_version = util::w2u8(r[L"DriverVersion"]);
                g.adapter_ram    = util::w2u8(r[L"AdapterRAM"]);
                info.gpus.push_back(std::move(g));
            }
        }
        // 磁盘
        {
            // MediaType: 0/未指定/UNKNOWN, 3=HDD, 4=SSD, 5=SCM
            auto rows = wmiQuery(svc, L"SELECT Model, MediaType, Size, InterfaceType FROM Win32_DiskDrive",
                                 { L"Model", L"MediaType", L"Size", L"InterfaceType" });
            for (auto& r : rows) {
                DiskInfo d;
                d.model          = util::w2u8(r[L"Model"]);
                d.size_bytes     = util::w2u8(r[L"Size"]);
                d.interface_type = util::w2u8(r[L"InterfaceType"]);
                std::wstring mt = r[L"MediaType"];
                if      (mt == L"4") d.media_type = "SSD";
                else if (mt == L"3") d.media_type = "HDD";
                else if (mt == L"5") d.media_type = "SCM";
                else d.media_type = "UNKNOWN(" + util::w2u8(mt) + ")";
                info.disks.push_back(std::move(d));
            }
        }
        info.ok = true;
    } while (false);

    if (svc) svc->Release();
    if (loc) loc->Release();
    if (comInited) CoUninitialize();
    return info.ok;
}
