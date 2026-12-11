// config.h - 配置项定义 + 简单 INI 解析（无第三方依赖）
#pragma once

#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include "util.h"

struct Config {
    // 采样
    uint32_t sample_interval_ms = 500;   // 常规采样间隔
    uint32_t top_n_processes    = 40;    // 记录 CPU+IO 最高的前 N 个进程
    uint32_t duration_seconds   = 0;     // 0 = 直到手动停止

    // 输出
    std::string output_dir = "logs";

    // 功能开关
    bool enable_frame_time     = true;   // ETW 帧时间（DxgKrnl Present）
    bool enable_process_events = true;   // ETW 进程创建/退出事件
    bool enable_gpu            = true;   // GPU（尽力而为，失败则静默跳过）
    bool enable_network        = true;   // 网络吞吐
    bool enable_file_io_hotspot = true;  // ETW 文件级 IO 热点（Kernel-File）
    bool enable_thermal        = true;   // 散热/频率/显存（CPU%性能、温度、GPU显存/频率）
    bool enable_window         = true;   // 窗口/焦点/显示模式

    // 突发采样：检测到磁盘队列长度超阈值时自动提升采样率抓尖峰
    bool     enable_burst               = true;
    uint32_t burst_interval_ms          = 100;
    double   burst_queue_length_thresh  = 8.0;   // 物理磁盘队列长度阈值
    uint32_t burst_hold_ms              = 5000;  // 突发状态保持时长

    // 关注进程（小写进程名，不含路径，用于打标记；空 = 全部）
    std::vector<std::string> focus_processes;

    // 文件 IO 热点：每个窗口输出的热点文件数、冲刷窗口
    uint32_t file_io_hotspot_top = 100;
    uint32_t file_io_hotspot_interval_ms = 5000;

    // 帧时间判定
    // idle_reset：呈现间隔超过该值视为应用空闲（最小化/无动画），重开统计，不计为帧
    double   frame_idle_reset_ms = 1000.0;
    uint32_t frame_stutter_ms    = 20;    // 卡顿阈值下限（最终阈值取 max(该值, 基线×倍数)）
    double   frame_stutter_ratio = 3.0;   // 相对该进程自身基线中位数的离群倍数

    // 散热/频率采集间隔
    uint32_t thermal_interval_ms = 2000;

    // 窗口/焦点采集间隔
    uint32_t window_poll_interval_ms = 1000;

    // 热键（VK 码）。F8=0x77 打点，F12=0x7B 退出
    uint32_t mark_hotkey_vk = 0x77;
    uint32_t quit_hotkey_vk = 0x7B;

    // 解析 INI。未知键忽略。
    bool loadIni(const std::string& path, std::string& err);
};

inline bool parseBool(const std::string& v, bool def) {
    std::string s = util::toLower(util::trim(v));
    if (s == "true" || s == "1" || s == "yes" || s == "on") return true;
    if (s == "false" || s == "0" || s == "no" || s == "off") return false;
    return def;
}

inline uint32_t parseU32(const std::string& v, uint32_t def) {
    std::string s = util::trim(v);
    if (s.empty()) return def;
    char* end = nullptr;
    unsigned long long x = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str()) return def;
    return static_cast<uint32_t>(x);
}

inline double parseDouble(const std::string& v, double def) {
    std::string s = util::trim(v);
    if (s.empty()) return def;
    char* end = nullptr;
    double x = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) return def;
    return x;
}

inline bool Config::loadIni(const std::string& path, std::string& err) {
    std::ifstream f(path);
    if (!f.is_open()) {
        err = "无法打开配置文件: " + path;
        return false;
    }
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(f, line)) {
        // 去掉注释
        size_t h = line.find_first_of("#;");
        if (h != std::string::npos) line = line.substr(0, h);
        line = util::trim(line);
        if (line.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = util::toLower(util::trim(line.substr(0, eq)));
        std::string v = util::trim(line.substr(eq + 1));
        if (!k.empty()) kv[k] = v;
    }

    auto get = [&](const char* key) -> std::string {
        auto it = kv.find(key);
        return it == kv.end() ? std::string() : it->second;
    };

    if (auto v = get("sample_interval_ms"); !v.empty()) sample_interval_ms = parseU32(v, sample_interval_ms);
    if (auto v = get("top_n_processes"); !v.empty())    top_n_processes    = parseU32(v, top_n_processes);
    if (auto v = get("duration_seconds"); !v.empty())   duration_seconds   = parseU32(v, duration_seconds);
    if (auto v = get("output_dir"); !v.empty())         output_dir         = util::trim(v);
    if (auto v = get("enable_frame_time"); !v.empty())     enable_frame_time     = parseBool(v, enable_frame_time);
    if (auto v = get("enable_process_events"); !v.empty()) enable_process_events = parseBool(v, enable_process_events);
    if (auto v = get("enable_gpu"); !v.empty())            enable_gpu            = parseBool(v, enable_gpu);
    if (auto v = get("enable_network"); !v.empty())        enable_network        = parseBool(v, enable_network);
    if (auto v = get("enable_file_io_hotspot"); !v.empty()) enable_file_io_hotspot = parseBool(v, enable_file_io_hotspot);
    if (auto v = get("enable_thermal"); !v.empty())         enable_thermal = parseBool(v, enable_thermal);
    if (auto v = get("enable_window"); !v.empty())          enable_window = parseBool(v, enable_window);
    if (auto v = get("file_io_hotspot_top"); !v.empty())   file_io_hotspot_top   = parseU32(v, file_io_hotspot_top);
    if (auto v = get("file_io_hotspot_interval_ms"); !v.empty()) file_io_hotspot_interval_ms = parseU32(v, file_io_hotspot_interval_ms);
    if (auto v = get("frame_idle_reset_ms"); !v.empty())   frame_idle_reset_ms   = parseDouble(v, frame_idle_reset_ms);
    if (auto v = get("frame_stutter_ms"); !v.empty())      frame_stutter_ms      = parseU32(v, frame_stutter_ms);
    if (auto v = get("frame_stutter_ratio"); !v.empty())   frame_stutter_ratio   = parseDouble(v, frame_stutter_ratio);
    if (auto v = get("thermal_interval_ms"); !v.empty())    thermal_interval_ms   = parseU32(v, thermal_interval_ms);
    if (auto v = get("window_poll_interval_ms"); !v.empty()) window_poll_interval_ms = parseU32(v, window_poll_interval_ms);
    if (auto v = get("enable_burst"); !v.empty())          enable_burst          = parseBool(v, enable_burst);
    if (auto v = get("burst_interval_ms"); !v.empty())     burst_interval_ms     = parseU32(v, burst_interval_ms);
    if (auto v = get("burst_queue_length_threshold"); !v.empty()) burst_queue_length_thresh = parseDouble(v, burst_queue_length_thresh);
    if (auto v = get("burst_hold_ms"); !v.empty())         burst_hold_ms         = parseU32(v, burst_hold_ms);
    if (auto v = get("mark_hotkey_vk"); !v.empty())        mark_hotkey_vk        = parseU32(v, mark_hotkey_vk);
    if (auto v = get("quit_hotkey_vk"); !v.empty())        quit_hotkey_vk        = parseU32(v, quit_hotkey_vk);
    if (auto v = get("focus_processes"); !v.empty()) {
        // ';' 与 ',' 均作分隔符：统一替换后再单次分割，避免重复/产生含分隔符的虚假条目
        for (auto& ch : v) if (ch == ',') ch = ';';
        focus_processes.clear();
        for (auto& p : util::split(v, ';')) {
            std::string t = util::trim(p);
            if (!t.empty()) focus_processes.push_back(util::toLower(t));
        }
    }
    err.clear();
    return true;
}
