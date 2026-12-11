// util.h - 通用工具：时间戳、字符串、CSV 转义
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <algorithm>

namespace util {

// ---------------------------------------------------------------------------
// 时间：统一使用系统时间 FILETIME（100ns 单位）。
// 所有模块（原生采样 / PDH / ETW 事件）都用同一时间轴，
// 以便把"掉帧时刻"与"进程 CPU/IO"精确对齐。
// ---------------------------------------------------------------------------

// 当前系统时间，100ns 精度（Win8+ 用高精度接口）。
inline uint64_t nowFileTime100ns() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

// 自 start100ns 起经过的毫秒数。
inline uint64_t elapsedMs(uint64_t ft100ns, uint64_t start100ns) {
    if (ft100ns < start100ns) return 0;
    return (ft100ns - start100ns) / 10000ULL;
}

// 格式化为 "YYYY-MM-DD HH:MM:SS.mmm"
inline std::string formatWallclock(uint64_t ft100ns) {
    FILETIME ft;
    ft.dwLowDateTime  = static_cast<DWORD>(ft100ns & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(ft100ns >> 32);
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st)) {
        return "0000-00-00 00:00:00.000";
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay),
                  static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond),
                  static_cast<unsigned>(st.wMilliseconds));
    return std::string(buf);
}

// ---------------------------------------------------------------------------
// 字符串
// ---------------------------------------------------------------------------

// 宽字符串 -> UTF-8
inline std::string w2u8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        &s[0], n, nullptr, nullptr);
    return s;
}

inline std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

inline std::string toLower(const std::string& s) {
    std::string r = s;
    std::transform(r.begin(), r.end(), r.begin(),
                   [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    return r;
}

inline std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// ---------------------------------------------------------------------------
// CSV
// ---------------------------------------------------------------------------

// 若字段含逗号/引号/换行或首尾空格则加引号并转义。
inline std::string csvEscape(const std::string& s) {
    bool need = false;
    for (char c : s) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') { need = true; break; }
    }
    if (!need && !s.empty() && s.front() != ' ' && s.back() != ' ') return s;

    std::string r;
    r.push_back('"');
    for (char c : s) {
        if (c == '"') r += "\"\"";
        else r.push_back(c);
    }
    r.push_back('"');
    return r;
}

// 组合一行 CSV（不含结尾换行）。
inline std::string joinRow(const std::vector<std::string>& cells) {
    std::string line;
    for (size_t i = 0; i < cells.size(); ++i) {
        if (i) line.push_back(',');
        line += csvEscape(cells[i]);
    }
    return line;
}

// 数值转字符串。
inline std::string dstr(double v, const char* fmt = "%.2f") {
    char buf[64];
    std::snprintf(buf, sizeof(buf), fmt, v);
    return std::string(buf);
}

} // namespace util
