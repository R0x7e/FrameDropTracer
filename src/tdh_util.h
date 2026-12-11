// tdh_util.h - TDH 事件属性解析 + ETW 事件自诊断（供 file_io / frame_time 共用）
//
// 设计目的：
//   1. 事件类型不再硬编码猜测，改为读取 provider 清单（TdhGetEventInformation）
//      给出的属性名与 Task 名，兼容新旧版本 Windows 的事件 ID 差异；
//   2. 首次遇到某个 (EventId, Version) 时，把 Task/Opcode/属性名写入
//      etw_diagnostics.txt，便于在不同系统上快速确认字段是否变化。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <evntcons.h>
#include <tdh.h>

#include <string>
#include <vector>
#include <fstream>
#include <mutex>
#include <unordered_set>
#include <cstdint>
#include <cstdio>
#include <cwchar>

namespace tdhx {

// 宽字符转 UTF-8：诊断文件里直接强转 std::string(w.begin(), w.end()) 会把
// 非 ASCII 字符（如 Opcode 名）打成乱码。
inline std::string w2u8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        &s[0], n, nullptr, nullptr);
    return s;
}

// MinGW 的 tdh.h 未定义 TDH_INTYPE_*，这里用独立命名补上（值取自官方 tdh.h）
enum InType : USHORT {
    InTypeNull                    = 0,
    InTypeUnicodeString           = 1,
    InTypeAnsiString              = 2,
    InTypeCountedString           = 300,
    InTypeReversedCountedString   = 301,
    InTypeNonNullTerminatedString = 302,
};

// 读取属性的原始字节。属性不存在返回 false。
inline bool getRaw(PEVENT_RECORD rec, const wchar_t* name, std::vector<BYTE>* out, ULONG* sizeOut = nullptr) {
    if (!rec || !name || !out) return false;
    PROPERTY_DATA_DESCRIPTOR desc = {};
    desc.PropertyName = reinterpret_cast<ULONGLONG>(name);
    desc.ArrayIndex = ULONG_MAX;
    ULONG size = 0;
    if (TdhGetPropertySize(rec, 0, nullptr, 1, &desc, &size) != ERROR_SUCCESS || size == 0)
        return false;
    out->assign(size, 0);
    if (TdhGetProperty(rec, 0, nullptr, 1, &desc, size, out->data()) != ERROR_SUCCESS)
        return false;
    if (sizeOut) *sizeOut = size;
    return true;
}

// 读取 32/64 位整型属性（Pointer 按 8 字节、UInt32 按 4 字节处理）
inline bool getU64(PEVENT_RECORD rec, const wchar_t* name, uint64_t* out) {
    std::vector<BYTE> buf;
    ULONG size = 0;
    if (!getRaw(rec, name, &buf, &size) || !out) return false;
    if (size == sizeof(uint32_t)) {
        *out = *reinterpret_cast<const uint32_t*>(buf.data());
        return true;
    }
    if (size == sizeof(uint64_t)) {
        *out = *reinterpret_cast<const uint64_t*>(buf.data());
        return true;
    }
    return false;
}

// 读取事件元数据（PTRACE_EVENT_INFO）。buf 需由调用方持有生命周期。
inline bool getInfo(PEVENT_RECORD rec, std::vector<BYTE>* buf, PTRACE_EVENT_INFO* out) {
    if (!rec || !buf || !out) return false;
    ULONG size = 0;
    ULONG s = TdhGetEventInformation(rec, 0, nullptr, nullptr, &size);
    if (s != ERROR_INSUFFICIENT_BUFFER || size == 0) return false;
    buf->assign(size, 0);
    auto* info = reinterpret_cast<PTRACE_EVENT_INFO>(buf->data());
    if (TdhGetEventInformation(rec, 0, nullptr, info, &size) != ERROR_SUCCESS) return false;
    *out = info;
    return true;
}

inline const wchar_t* strAt(const std::vector<BYTE>& buf, ULONG offset) {
    if (offset == 0 || offset == 0xFFFFFFFFUL || offset >= buf.size()) return nullptr;
    return reinterpret_cast<const wchar_t*>(buf.data() + offset);
}

inline std::wstring propNameAt(PTRACE_EVENT_INFO info, const std::vector<BYTE>& buf, ULONG i) {
    if (!info || i >= info->TopLevelPropertyCount) return std::wstring();
    const wchar_t* p = strAt(buf, info->EventPropertyInfoArray[i].NameOffset);
    return p ? std::wstring(p) : std::wstring();
}

inline std::wstring taskName(PTRACE_EVENT_INFO info, const std::vector<BYTE>& buf) {
    const wchar_t* p = info ? strAt(buf, info->TaskNameOffset) : nullptr;
    return p ? std::wstring(p) : std::wstring();
}

inline std::wstring opcodeName(PTRACE_EVENT_INFO info, const std::vector<BYTE>& buf) {
    const wchar_t* p = info ? strAt(buf, info->OpcodeNameOffset) : nullptr;
    return p ? std::wstring(p) : std::wstring();
}

// 取某属性的 InType
inline bool propInType(PTRACE_EVENT_INFO info, const std::vector<BYTE>& buf,
                       const wchar_t* name, USHORT* out) {
    if (!info || !name || !out) return false;
    for (ULONG i = 0; i < info->TopLevelPropertyCount; ++i) {
        const wchar_t* p = strAt(buf, info->EventPropertyInfoArray[i].NameOffset);
        if (p && wcscmp(p, name) == 0) {
            *out = info->EventPropertyInfoArray[i].nonStructType.InType;
            return true;
        }
    }
    return false;
}

// 是否存在某属性（不区分大小写）
inline bool hasProp(PTRACE_EVENT_INFO info, const std::vector<BYTE>& buf, const wchar_t* name) {
    if (!info || !name) return false;
    for (ULONG i = 0; i < info->TopLevelPropertyCount; ++i) {
        const wchar_t* p = strAt(buf, info->EventPropertyInfoArray[i].NameOffset);
        if (p && _wcsicmp(p, name) == 0) return true;
    }
    return false;
}

// 按 InType 解析字符串属性（兼容 null 结尾 / counted / 非 null 结尾）
inline bool getStr(PEVENT_RECORD rec, const wchar_t* name, USHORT inType, std::wstring* out) {
    if (!out) return false;
    std::vector<BYTE> buf;
    ULONG size = 0;
    if (!getRaw(rec, name, &buf, &size)) return false;

    buf.resize(size + sizeof(wchar_t) * 2, 0);  // 余量，防非 null 结尾越界
    const wchar_t* ws = reinterpret_cast<const wchar_t*>(buf.data());
    const size_t maxW = size / sizeof(wchar_t);

    switch (inType) {
    case InTypeCountedString: {
        if (size < 2) return false;
        USHORT len = *reinterpret_cast<const USHORT*>(buf.data());
        if (len > 0 && (len % 2) == 0 && static_cast<size_t>(len) + 2 <= size) {
            out->assign(reinterpret_cast<const wchar_t*>(buf.data() + 2), len / 2);
            while (!out->empty() && out->back() == L'\0') out->pop_back();
            return !out->empty();
        }
        return false;
    }
    case InTypeNonNullTerminatedString:
        if (maxW > 0) { out->assign(ws, maxW); return !out->empty(); }
        return false;
    case InTypeUnicodeString:
    case InTypeAnsiString:
    default: {
        for (size_t i = 0; i < maxW; ++i) {
            if (ws[i] == L'\0') {
                if (i == 0) return false;
                out->assign(ws, i);
                return true;
            }
        }
        if (maxW > 0) { out->assign(ws, maxW); return !out->empty(); }
        return false;
    }
    }
}

// 生成一行可读的事件描述，用于 etw_diagnostics.txt
inline std::string describe(PEVENT_RECORD rec) {
    const EVENT_DESCRIPTOR& d = rec->EventHeader.EventDescriptor;
    std::vector<BYTE> buf;
    PTRACE_EVENT_INFO info = nullptr;
    std::string s;
    char head[96];
    std::snprintf(head, sizeof(head), "id=%u ver=%u task=%u opcode=%u ",
                  static_cast<unsigned>(d.Id), static_cast<unsigned>(d.Version),
                  static_cast<unsigned>(d.Task), static_cast<unsigned>(d.Opcode));
    s += head;
    if (getInfo(rec, &buf, &info)) {
        std::wstring tn = taskName(info, buf);
        std::wstring on = opcodeName(info, buf);
        s += "taskName=";
        s += tn.empty() ? "?" : w2u8(tn);
        s += " opcodeName=";
        s += on.empty() ? "?" : w2u8(on);
        s += " props=";
        for (ULONG i = 0; i < info->TopLevelPropertyCount; ++i) {
            std::wstring n = propNameAt(info, buf, i);
            if (i) s += ",";
            if (n.empty()) s += "?";
            else s += w2u8(n);
        }
    } else {
        s += "(no metadata)";
    }
    return s;
}

} // namespace tdhx

// 事件形状自诊断：每个 (EventId, Version) 只记一行
class EtwDiag {
public:
    void open(const std::string& path) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (f_.is_open()) return;
        f_.open(path.c_str(), std::ios::out | std::ios::app);
    }
    void noteOnce(uint32_t key, const std::string& text) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!f_.is_open()) return;
        if (!seen_.insert(key).second) return;
        f_ << text << "\n";
        f_.flush();
    }
    bool opened() const { return f_.is_open(); }

private:
    std::ofstream f_;
    std::unordered_set<uint32_t> seen_;
    mutable std::mutex mtx_;
};
