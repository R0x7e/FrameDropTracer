// pdh_util.h - PDH 查询的 RAII 封装 + 实例枚举
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <pdh.h>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>

// MinGW 的 pdh.h 不会引入 pdhmsg.h，需自行补定义。
// 注意：PDH_MORE_DATA 的正确值是 0x800007D2；
// 0x800007D1 是 PDH_CSTATUS_NO_INSTANCE（实例不存在），
// 若误用会导致 pdhEnumInstances 首轮调用恒判定失败、磁盘/GPU/网络实例全部枚举不到。
#ifndef PDH_MORE_DATA
#define PDH_MORE_DATA ((PDH_STATUS)0x800007D2L)
#endif
#ifndef PDH_CSTATUS_NO_INSTANCE
#define PDH_CSTATUS_NO_INSTANCE ((PDH_STATUS)0x800007D1L)
#endif

// PDH 查询句柄 RAII。
class PdhQueryGuard {
public:
    PdhQueryGuard() = default;
    ~PdhQueryGuard() { close(); }
    PdhQueryGuard(const PdhQueryGuard&) = delete;
    PdhQueryGuard& operator=(const PdhQueryGuard&) = delete;

    bool init() {
        if (query_) return true;
        return PdhOpenQueryW(nullptr, 0, &query_) == ERROR_SUCCESS;
    }
    bool addCounter(const std::wstring& path, PDH_HCOUNTER* out = nullptr) {
        PDH_HCOUNTER c = nullptr;
        PDH_STATUS s = PdhAddEnglishCounterW(query_, path.c_str(), 0, &c);
        if (s != ERROR_SUCCESS) return false;
        if (out) *out = c;
        counters_.push_back(c);
        return true;
    }
    PDH_STATUS collect() { return PdhCollectQueryData(query_); }
    double getValue(PDH_HCOUNTER c) {
        PDH_FMT_COUNTERVALUE v;
        if (PdhGetFormattedCounterValue(c, PDH_FMT_DOUBLE, nullptr, &v) != ERROR_SUCCESS)
            return 0.0;
        return v.doubleValue;
    }
    void close() {
        if (query_) { PdhCloseQuery(query_); query_ = nullptr; }
        counters_.clear();
    }

private:
    PDH_HQUERY query_ = nullptr;
    std::vector<PDH_HCOUNTER> counters_;
};

// 枚举 PDH 对象实例名（如 PhysicalDisk 的 "0 C:" 等）。
// 注意：PdhEnumObjectItemsW 的 *Length 参数单位是“字符数”（WCHAR 个数，含结尾双 \0），
// 不是字节数。若误按字节折半分配缓冲区，PDH 写入时会越界破坏堆（0xC0000374）。
inline std::vector<std::wstring> pdhEnumInstances(const wchar_t* objectName) {
    std::vector<std::wstring> out;
    DWORD counterListLen = 0;
    DWORD instanceListLen = 0;
    PDH_STATUS s = PdhEnumObjectItemsW(nullptr, nullptr, objectName,
                                       nullptr, &counterListLen,
                                       nullptr, &instanceListLen,
                                       PERF_DETAIL_WIZARD, 0);
    // 对象不存在 / 无实例：正常返回空集，不视为错误。
    if (s == PDH_CSTATUS_NO_INSTANCE) return out;
    if (s != PDH_MORE_DATA) return out;
    if (counterListLen == 0 || instanceListLen == 0) return out;

    std::vector<wchar_t> counterBuf(counterListLen + 1, 0);
    std::vector<wchar_t> instanceBuf(instanceListLen + 1, 0);

    s = PdhEnumObjectItemsW(nullptr, nullptr, objectName,
                            counterBuf.data(), &counterListLen,
                            instanceBuf.data(), &instanceListLen,
                            PERF_DETAIL_WIZARD, 0);
    if (s != ERROR_SUCCESS) return out;

    // 多字符串：以双 \0 结尾，逐个提取。
    wchar_t* p = instanceBuf.data();
    wchar_t* end = instanceBuf.data() + instanceBuf.size();
    while (p < end && *p != L'\0') {
        std::wstring inst(p);
        if (!inst.empty()) out.push_back(inst);
        p += inst.size() + 1;
    }
    return out;
}
