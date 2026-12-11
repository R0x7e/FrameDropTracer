// main.cpp - FrameDropTracer 主控：编排各采集器，采样循环 + 突发采样
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <chrono>
#include <algorithm>

#include "util.h"
#include "config.h"
#include "writer.h"
#include "system_info.h"
#include "system_metrics.h"
#include "process_metrics.h"
#include "process_name_cache.h"
#include "etw_session.h"
#include "event_collector.h"
#include "frame_time.h"
#include "file_io_collector.h"
#include "thermal_metrics.h"
#include "window_focus.h"
#include "marker.h"

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "tdh.lib")
#endif

namespace {

std::atomic<bool> g_quit{ false };

// ETW 事件截止时间（100ns 时间戳）。0 = 不限制；采样结束置位后，晚到的 ETW 事件被丢弃。
std::atomic<uint64_t> etwCutoffFt{ 0 };

BOOL WINAPI ctrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_quit.store(true);
        return TRUE;
    }
    return FALSE;
}

std::wstring u8tow(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

void mkdirs(const std::wstring& path) {
    std::wstring cur;
    for (size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == L'\\' || path[i] == L'/') {
            if (!cur.empty()) CreateDirectoryW(cur.c_str(), nullptr);
        }
        if (i < path.size()) cur.push_back(path[i]);
    }
}

std::string jsonEscape(const std::string& s) {
    std::string r;
    for (char c : s) {
        switch (c) {
            case '"':  r += "\\\""; break;
            case '\\': r += "\\\\"; break;
            case '\n': r += "\\n"; break;
            case '\r': r += "\\r"; break;
            case '\t': r += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    r += buf;
                } else {
                    r.push_back(c);
                }
        }
    }
    return r;
}

// exe 所在目录（供输出目录默认定位，避免管理员运行后 CWD 变成 System32）
std::string getExeDir() {
    wchar_t buf[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::string(".") : util::w2u8(p.substr(0, pos));
}

bool isAbsolutePath(const std::string& p) {
    if (p.empty()) return false;
    if (p[0] == '\\' || p[0] == '/') return true;
    return (p.size() >= 2 && p[1] == ':');
}

std::string wallclockCompact(uint64_t ft) {
    FILETIME f;
    f.dwLowDateTime = static_cast<DWORD>(ft & 0xFFFFFFFFULL);
    f.dwHighDateTime = static_cast<DWORD>(ft >> 32);
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&f, &st)) return "stamp";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u",
                  static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
    return std::string(buf);
}

bool isAdmin() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    BOOL isMember = FALSE;
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID adminSid = nullptr;
    if (AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminSid)) {
        CheckTokenMembership(token, adminSid, &isMember);
        FreeSid(adminSid);
    }
    CloseHandle(token);
    return isMember != FALSE;
}

void writeConfigSnapshot(const Config& cfg, const std::string& path) {
    std::string j;
    j += "{\n";
    j += "  \"sample_interval_ms\": " + std::to_string(cfg.sample_interval_ms) + ",\n";
    j += "  \"top_n_processes\": " + std::to_string(cfg.top_n_processes) + ",\n";
    j += "  \"duration_seconds\": " + std::to_string(cfg.duration_seconds) + ",\n";
    j += "  \"output_dir\": \"" + jsonEscape(cfg.output_dir) + "\",\n";
    j += "  \"enable_frame_time\": " + std::string(cfg.enable_frame_time ? "true" : "false") + ",\n";
    j += "  \"enable_process_events\": " + std::string(cfg.enable_process_events ? "true" : "false") + ",\n";
    j += "  \"enable_gpu\": " + std::string(cfg.enable_gpu ? "true" : "false") + ",\n";
    j += "  \"enable_network\": " + std::string(cfg.enable_network ? "true" : "false") + ",\n";
    j += "  \"enable_file_io_hotspot\": " + std::string(cfg.enable_file_io_hotspot ? "true" : "false") + ",\n";
    j += "  \"enable_thermal\": " + std::string(cfg.enable_thermal ? "true" : "false") + ",\n";
    j += "  \"enable_window\": " + std::string(cfg.enable_window ? "true" : "false") + ",\n";
    j += "  \"file_io_hotspot_top\": " + std::to_string(cfg.file_io_hotspot_top) + ",\n";
    j += "  \"file_io_hotspot_interval_ms\": " + std::to_string(cfg.file_io_hotspot_interval_ms) + ",\n";
    j += "  \"frame_idle_reset_ms\": " + util::dstr(cfg.frame_idle_reset_ms, "%.0f") + ",\n";
    j += "  \"frame_stutter_ms\": " + std::to_string(cfg.frame_stutter_ms) + ",\n";
    j += "  \"frame_stutter_ratio\": " + util::dstr(cfg.frame_stutter_ratio, "%.2f") + ",\n";
    j += "  \"thermal_interval_ms\": " + std::to_string(cfg.thermal_interval_ms) + ",\n";
    j += "  \"window_poll_interval_ms\": " + std::to_string(cfg.window_poll_interval_ms) + ",\n";
    j += "  \"enable_burst\": " + std::string(cfg.enable_burst ? "true" : "false") + ",\n";
    j += "  \"burst_interval_ms\": " + std::to_string(cfg.burst_interval_ms) + ",\n";
    j += "  \"burst_queue_length_threshold\": " + std::to_string(cfg.burst_queue_length_thresh) + ",\n";
    j += "  \"burst_hold_ms\": " + std::to_string(cfg.burst_hold_ms) + ",\n";
    j += "  \"mark_hotkey_vk\": " + std::to_string(cfg.mark_hotkey_vk) + ",\n";
    j += "  \"quit_hotkey_vk\": " + std::to_string(cfg.quit_hotkey_vk) + ",\n";
    j += "  \"focus_processes\": [";
    for (size_t i = 0; i < cfg.focus_processes.size(); ++i) {
        if (i) j += ", ";
        j += "\"" + jsonEscape(cfg.focus_processes[i]) + "\"";
    }
    j += "]\n}\n";

    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") == 0 && f) {
        fwrite(j.data(), 1, j.size(), f);
        fclose(f);
    }
}

void writeSystemInfoJson(const SystemInfo& si, const std::string& path) {
    std::string j;
    j += "{\n";
    j += "  \"os_caption\": \"" + jsonEscape(si.os_caption) + "\",\n";
    j += "  \"os_version\": \"" + jsonEscape(si.os_version) + "\",\n";
    j += "  \"os_build\": \"" + jsonEscape(si.os_build) + "\",\n";
    j += "  \"cpu_name\": \"" + jsonEscape(si.cpu_name) + "\",\n";
    j += "  \"cpu_cores\": \"" + jsonEscape(si.cpu_cores) + "\",\n";
    j += "  \"cpu_logical\": \"" + jsonEscape(si.cpu_logical) + "\",\n";
    j += "  \"cpu_max_mhz\": \"" + jsonEscape(si.cpu_max_mhz) + "\",\n";
    j += "  \"total_ram_bytes\": \"" + jsonEscape(si.total_ram_bytes) + "\",\n";
    j += "  \"computer_model\": \"" + jsonEscape(si.computer_model) + "\",\n";
    j += "  \"gpus\": [";
    for (size_t i = 0; i < si.gpus.size(); ++i) {
        if (i) j += ", ";
        j += "{\"name\":\"" + jsonEscape(si.gpus[i].name) + "\",";
        j += "\"driver_version\":\"" + jsonEscape(si.gpus[i].driver_version) + "\",";
        j += "\"adapter_ram\":\"" + jsonEscape(si.gpus[i].adapter_ram) + "\"}";
    }
    j += "],\n";
    j += "  \"disks\": [";
    for (size_t i = 0; i < si.disks.size(); ++i) {
        if (i) j += ", ";
        j += "{\"model\":\"" + jsonEscape(si.disks[i].model) + "\",";
        j += "\"media_type\":\"" + jsonEscape(si.disks[i].media_type) + "\",";
        j += "\"size_bytes\":\"" + jsonEscape(si.disks[i].size_bytes) + "\",";
        j += "\"interface_type\":\"" + jsonEscape(si.disks[i].interface_type) + "\"}";
    }
    j += "]\n}\n";

    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") == 0 && f) {
        fwrite(j.data(), 1, j.size(), f);
        fclose(f);
    }
}

void printUsage() {
    std::printf(
        "FrameDropTracer - 网吧掉帧排查记录工具\n"
        "用法: FrameDropTracer.exe [配置文件.ini] [选项]\n\n"
        "选项:\n"
        "  --config <path>      指定配置文件（INI 格式）\n"
        "  --interval <ms>      采样间隔（覆盖配置文件）\n"
        "  --output <dir>       输出目录（覆盖配置文件）\n"
        "  --duration <sec>     运行时长，0 = 直到手动停止\n"
        "  --top <n>            记录的进程数\n"
        "  --focus <names>      关注进程名，分号分隔（如 game.exe;ace.exe）\n"
        "  --no-frametime       关闭帧时间采集\n"
        "  --no-events          关闭进程事件采集\n"
        "  --no-gpu             关闭 GPU 采集\n"
        "  --no-network         关闭网络采集\n"
        "  --no-fileio          关闭文件级 IO 热点采集（ETW，开销较高）\n"
        "  --no-thermal         关闭散热/频率/显存采集\n"
        "  --no-window          关闭窗口/焦点/显示模式采集\n"
        "  --help               显示本帮助\n\n"
        "说明: 命令行参数优先于配置文件；未指定的项沿用配置文件或默认值。\n"
        "      进程数 0 视为使用默认值 40。\n\n"
        "热键: F8 打点(记录当前卡顿时刻)，F12 正常退出（可在配置中修改）\n"
        "提示: 建议以管理员身份运行（ETW 采集需要）。\n");
}

} // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    Config cfg;
    std::string configPath;

    // ---- 解析命令行（第一遍：仅定位配置文件与实际要应用的选项）----
    // 采用“先加载 INI，再应用 CLI”的两遍式解析，确保命令行参数真正覆盖配置文件，
    // 与 README「命令行参数（覆盖配置文件）」的承诺一致。
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") { printUsage(); return 0; }
        else if (a == "--config") { if (i + 1 < argc) configPath = argv[++i]; }
        else if (!a.empty() && a[0] != '-' && configPath.empty()) configPath = a;
        else if (!a.empty() && a[0] == '-') {
            // 跳过带值的选项的参数，避免把值误当配置文件路径
            static const char* withValue[] = {"--interval", "--output", "--duration", "--top", "--focus"};
            for (const char* o : withValue) {
                if (a == o && i + 1 < argc) { ++i; break; }
            }
        }
    }

    // ---- 加载配置文件（若存在）----
    if (!configPath.empty()) {
        std::string err;
        if (cfg.loadIni(configPath, err)) {
            std::printf("[info] 已加载配置: %s\n", configPath.c_str());
        } else {
            std::printf("[warn] %s，使用默认配置\n", err.c_str());
        }
    }

    // ---- 解析命令行（第二遍：覆盖 INI 中的同名配置）----
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") { printUsage(); return 0; }
        else if (a == "--config") { if (i + 1 < argc) ++i; }
        else if (a == "--interval") { if (i + 1 < argc) cfg.sample_interval_ms = (uint32_t)std::strtoul(argv[++i], nullptr, 10); }
        else if (a == "--output") { if (i + 1 < argc) cfg.output_dir = argv[++i]; }
        else if (a == "--duration") { if (i + 1 < argc) cfg.duration_seconds = (uint32_t)std::strtoul(argv[++i], nullptr, 10); }
        else if (a == "--top") { if (i + 1 < argc) cfg.top_n_processes = (uint32_t)std::strtoul(argv[++i], nullptr, 10); }
        else if (a == "--focus") {
            if (i + 1 < argc) {
                cfg.focus_processes.clear();
                for (auto& p : util::split(argv[++i], ';'))
                    if (!p.empty()) cfg.focus_processes.push_back(util::toLower(p));
            }
        }
        else if (a == "--no-frametime") cfg.enable_frame_time = false;
        else if (a == "--no-events") cfg.enable_process_events = false;
        else if (a == "--no-gpu") cfg.enable_gpu = false;
        else if (a == "--no-network") cfg.enable_network = false;
        else if (a == "--no-fileio") cfg.enable_file_io_hotspot = false;
        else if (a == "--no-thermal") cfg.enable_thermal = false;
        else if (a == "--no-window") cfg.enable_window = false;
        else if (!a.empty() && a[0] == '-' && a != "-") {
            std::printf("[warn] 未知参数: %s（已忽略，--help 查看支持项）\n", a.c_str());
        }
    }

    // 常规采样间隔合法性
    if (cfg.sample_interval_ms < 20) cfg.sample_interval_ms = 20;
    if (cfg.sample_interval_ms > 60000) cfg.sample_interval_ms = 60000;
    // 进程数合法性：0 或超范围时回落到默认 40（避免打印 0 却实际按 40 采样）
    if (cfg.top_n_processes == 0) cfg.top_n_processes = 40;
    if (cfg.top_n_processes > 500) cfg.top_n_processes = 500;
    // 文件 IO 热点冲刷窗口下限钳制（防止 0 导致每轮都冲刷）
    if (cfg.file_io_hotspot_interval_ms < 1000) cfg.file_io_hotspot_interval_ms = 1000;
    if (cfg.file_io_hotspot_top == 0) cfg.file_io_hotspot_top = 100;
    // 散热采集间隔下限钳制
    if (cfg.thermal_interval_ms < 500) cfg.thermal_interval_ms = 500;
    // 窗口焦点采集间隔下限钳制
    if (cfg.window_poll_interval_ms < 200) cfg.window_poll_interval_ms = 200;
    // 帧时间判定参数合法性
    if (cfg.frame_idle_reset_ms < 100) cfg.frame_idle_reset_ms = 100;
    if (cfg.frame_idle_reset_ms > 60000) cfg.frame_idle_reset_ms = 60000;
    if (cfg.frame_stutter_ms < 10) cfg.frame_stutter_ms = 10;
    if (cfg.frame_stutter_ratio < 1.0) cfg.frame_stutter_ratio = 1.0;

    std::printf("FrameDropTracer 启动\n");
    std::printf("  采样间隔: %u ms | 进程数: %u | 时长: %u s\n",
                cfg.sample_interval_ms, cfg.top_n_processes, cfg.duration_seconds);
    if (!isAdmin()) {
        std::printf("[warn] 未以管理员运行，ETW 采集可能失败；建议右键以管理员身份运行。\n");
    }

    timeBeginPeriod(1);

    const uint64_t startFt = util::nowFileTime100ns();
    const std::string stamp = wallclockCompact(startFt);

    // ---- 输出目录 ----
    // 相对路径基于 exe 所在目录解析（避免管理员运行后 CWD 变成 System32 导致日志找不到）
    std::string outRoot = cfg.output_dir.empty() ? "logs" : cfg.output_dir;
    if (!isAbsolutePath(outRoot)) {
        outRoot = getExeDir() + "\\" + outRoot;
    }
    std::string outDir = outRoot + "\\" + stamp;
    std::wstring outDirW = u8tow(outDir);
    mkdirs(outDirW);

    std::printf("[info] 输出目录: %s\n", outDir.c_str());

    // ---- 静态信息 + 配置快照 ----
    writeConfigSnapshot(cfg, outDir + "/config_snapshot.json");

    SystemInfo si;
    if (collectSystemInfo(si)) {
        writeSystemInfoJson(si, outDir + "/system_info.json");
        std::printf("[info] 系统信息: %s | %s | %s\n",
                    si.os_caption.c_str(), si.cpu_name.c_str(),
                    si.computer_model.c_str());
    } else {
        std::printf("[warn] 系统信息采集失败: %s\n", si.error.c_str());
    }

    // ---- 名称缓存 ----
    ProcessNameCache nameCache;

    // ---- 初始化采集器 ----
    SystemMetricsCollector sysMetrics;
    ProcessMetricsCollector procMetrics;
    EventCollector eventCollector;
    FrameTimeCollector frameCollector;
    FileIoCollector fileIoCollector;
    ThermalMetricsCollector thermalCollector;
    WindowFocusCollector windowCollector;
    Marker marker;

    std::string err;
    if (!sysMetrics.init(cfg, outDir + "/system_metrics.csv", err)) {
        std::printf("[warn] 系统指标初始化失败: %s\n", err.c_str());
    } else if (!err.empty()) {
        std::printf("[warn] 系统指标: %s\n", err.c_str());
    }
    if (!procMetrics.init(cfg, outDir + "/process_metrics.csv", &nameCache, err)) {
        std::printf("[warn] 进程指标初始化失败: %s\n", err.c_str());
    }
    if (cfg.enable_process_events) {
        if (!eventCollector.init(outDir + "/events.csv", &nameCache, err)) {
            std::printf("[warn] 进程事件初始化失败: %s\n", err.c_str());
        }
        eventCollector.setStart(startFt);
    }
    if (cfg.enable_frame_time) {
        if (!frameCollector.init(outDir + "/frametimes.csv", &nameCache, err)) {
            std::printf("[warn] 帧时间初始化失败: %s\n", err.c_str());
        }
        frameCollector.setOptions(cfg.frame_idle_reset_ms, cfg.frame_stutter_ms, cfg.frame_stutter_ratio);
        frameCollector.setDiagFile(outDir + "/etw_diag_frametime.txt");
        frameCollector.setStart(startFt);
    }
    if (cfg.enable_file_io_hotspot) {
        if (!fileIoCollector.init(outDir + "/file_io_hotspots.csv", &nameCache,
                                  cfg.file_io_hotspot_top, err)) {
            std::printf("[warn] 文件IO热点初始化失败: %s\n", err.c_str());
        }
        fileIoCollector.setDiagFile(outDir + "/etw_diag_fileio.txt");
    }
    if (cfg.enable_thermal) {
        if (!thermalCollector.init(outDir + "/thermal.csv", err)) {
            std::printf("[warn] 散热指标初始化失败: %s\n", err.c_str());
        }
    }
    if (cfg.enable_window) {
        if (!windowCollector.init(outDir + "/window_focus.csv", &nameCache, err)) {
            std::printf("[warn] 窗口焦点初始化失败: %s\n", err.c_str());
        }
    }

    // ---- ETW 会话 ----
    EtwSession etw;
    if (cfg.enable_process_events || cfg.enable_frame_time || cfg.enable_file_io_hotspot) {
        std::vector<ProviderEnable> providers;
        if (cfg.enable_process_events) {
            ProviderEnable p;
            p.guid = GUID_KernelProcess;
            p.any_keyword = 0x10; // WINEVENT_KEYWORD_PROCESS
            providers.push_back(p);
        }
        if (cfg.enable_frame_time) {
            ProviderEnable p;
            p.guid = GUID_DxgKrnl;
            p.any_keyword = 0x4000000008000001ULL; // PresentHistory/Present 关键字
            providers.push_back(p);
        }
        if (cfg.enable_file_io_hotspot) {
            ProviderEnable p;
            p.guid = GUID_KernelFile;
            // FILENAME(0x10) | READ(0x100) | WRITE(0x200)
            p.any_keyword = 0x10 | 0x100 | 0x200;
            providers.push_back(p);
        }

        // 采集截止时间：采样循环结束后，晚于该时间戳的 ETW 事件一律丢弃，
        // 避免关闭阶段（可能因驱动/会话原因变慢）继续把数据写入 CSV 造成时间轴撕裂。
        etw.setStopTimeoutMs(5000);
        etw.setCallback([&](PEVENT_RECORD rec) {
            uint64_t cut = etwCutoffFt.load(std::memory_order_relaxed);
            if (cut && static_cast<uint64_t>(rec->EventHeader.TimeStamp.QuadPart) > cut) return;
            if (cfg.enable_process_events) eventCollector.onEvent(rec);
            if (cfg.enable_frame_time) frameCollector.onEvent(rec);
            if (cfg.enable_file_io_hotspot) fileIoCollector.onEvent(rec);
        });

        if (!etw.start(L"FrameDropTracerSession", providers, err)) {
            std::printf("[warn] ETW 会话启动失败: %s\n", err.c_str());
        } else {
            if (!etw.warnings().empty()) {
                std::printf("[warn] %s\n", etw.warnings().c_str());
            }
            if (cfg.enable_frame_time) frameCollector.setPerfFreq(etw.perfFreq());
            std::printf("[info] ETW 会话已启动（进程事件=%s 帧时间=%s 文件IO=%s，时钟频率=%llu）\n",
                        cfg.enable_process_events ? "开" : "关",
                        cfg.enable_frame_time ? "开" : "关",
                        cfg.enable_file_io_hotspot ? "开" : "关",
                        static_cast<unsigned long long>(etw.perfFreq()));
        }
    }

    // ---- 热键 ----
    marker.setStart(startFt);
    if (!marker.init(outDir + "/marks.csv", cfg.mark_hotkey_vk, cfg.quit_hotkey_vk,
                     []() { g_quit.store(true); }, err)) {
        std::printf("[warn] 热键初始化失败: %s\n", err.c_str());
    } else {
        std::printf("[info] 热键: F8 打点，F12 退出\n");
    }

    SetConsoleCtrlHandler(ctrlHandler, TRUE);

    // ---- 采样循环 ----
    std::printf("[info] 开始记录，按 F12 或 Ctrl+C 停止...\n");

    uint64_t lastFlush = util::nowFileTime100ns();
    uint64_t lastFileIoFlush = util::nowFileTime100ns();
    uint64_t lastThermalSample = util::nowFileTime100ns();
    uint64_t lastWindowSample = util::nowFileTime100ns();
    uint64_t burstUntil = 0;
    uint64_t sampleCount = 0;

    while (!g_quit.load()) {
        uint64_t now = util::nowFileTime100ns();

        // 时长控制
        if (cfg.duration_seconds > 0 &&
            util::elapsedMs(now, startFt) >= (uint64_t)cfg.duration_seconds * 1000ULL) {
            break;
        }

        // 采集一次
        sysMetrics.sample(startFt);
        procMetrics.sample(startFt);
        sampleCount++;

        // 散热/频率/显存采集（独立较低频率）
        if (cfg.enable_thermal &&
            util::elapsedMs(now, lastThermalSample) >= cfg.thermal_interval_ms) {
            thermalCollector.sample(startFt);
            lastThermalSample = now;
        }

        // 窗口/焦点/显示模式采集（独立频率）
        if (cfg.enable_window &&
            util::elapsedMs(now, lastWindowSample) >= cfg.window_poll_interval_ms) {
            windowCollector.sample(startFt);
            lastWindowSample = now;
        }

        // 突发采样：磁盘队列长度超阈值 -> 提升采样率并保持一段时间
        uint32_t interval = cfg.sample_interval_ms;
        if (cfg.enable_burst) {
            bool over = sysMetrics.lastMaxDiskQueueLength() > cfg.burst_queue_length_thresh;
            if (over) {
                burstUntil = now + (uint64_t)cfg.burst_hold_ms * 10000ULL;
            }
            if (now < burstUntil) interval = cfg.burst_interval_ms;
        }

        // 周期 flush（防止异常退出丢数据）
        if (util::elapsedMs(now, lastFlush) >= 5000) {
            sysMetrics.flush();
            procMetrics.flush();
            eventCollector.flush();
            frameCollector.flush();
            thermalCollector.flush();
            windowCollector.flush();
            marker.flush();
            lastFlush = now;
        }

        // 文件 IO 热点冲刷（独立窗口）
        if (cfg.enable_file_io_hotspot &&
            util::elapsedMs(now, lastFileIoFlush) >= cfg.file_io_hotspot_interval_ms) {
            fileIoCollector.flushHotspots(startFt, now);
            fileIoCollector.flush();
            lastFileIoFlush = now;
        }

        if (interval < 1) interval = 1;
        Sleep(interval);
    }

    // ---- 关闭 ----
    // 先钉住数据截止时间：此后到达的 ETW 事件（延迟投递/关闭阶段）不再写盘，
    // 保证所有 CSV 处于同一时间轴上。
    const uint64_t stopFt = util::nowFileTime100ns();
    etwCutoffFt.store(stopFt);
    std::printf("[info] 正在停止...\n");

    auto shutdownStep = [](const char* name, auto&& fn) {
        uint64_t t0 = util::nowFileTime100ns();
        fn();
        uint64_t ms = util::elapsedMs(util::nowFileTime100ns(), t0);
        if (ms >= 200) std::printf("[time] 关闭 %-12s %llu ms\n", name,
                                   static_cast<unsigned long long>(ms));
    };

    shutdownStep("hotkey", [&] { marker.shutdown(); });
    shutdownStep("etw", [&] { etw.stop(); });
    shutdownStep("events", [&] { eventCollector.shutdown(); });
    shutdownStep("frametime", [&] { frameCollector.shutdown(); });
    if (cfg.enable_file_io_hotspot) {
        shutdownStep("fileio-flush", [&] { fileIoCollector.flushHotspots(startFt, stopFt); });
    }
    shutdownStep("fileio", [&] { fileIoCollector.shutdown(); });
    shutdownStep("thermal", [&] { thermalCollector.shutdown(); });
    shutdownStep("window", [&] { windowCollector.shutdown(); });
    shutdownStep("process", [&] { procMetrics.shutdown(); });
    shutdownStep("system", [&] { sysMetrics.shutdown(); });
    SetConsoleCtrlHandler(ctrlHandler, FALSE);
    timeEndPeriod(1);

    std::printf("[done] 数据已保存到 %s\n", outDir.c_str());
    std::printf("       文件: system_metrics.csv / process_metrics.csv");
    if (cfg.enable_process_events) std::printf(" / events.csv");
    if (cfg.enable_frame_time) std::printf(" / frametimes.csv");
    if (cfg.enable_file_io_hotspot) std::printf(" / file_io_hotspots.csv");
    if (cfg.enable_thermal) std::printf(" / thermal.csv");
    if (cfg.enable_window) std::printf(" / window_focus.csv");
    std::printf(" / marks.csv / system_info.json / config_snapshot.json");
    if (cfg.enable_frame_time || cfg.enable_file_io_hotspot) std::printf(" / etw_diag_*.txt");
    std::printf("\n");

    // ---- 退出摘要（免 Python，直接给初步结论）----
    uint64_t endFt = util::nowFileTime100ns();
    uint64_t durMs = util::elapsedMs(endFt, startFt);
    std::printf("\n========================================\n");
    std::printf("[摘要] 采集时长: %llu 秒 | 采样 %llu 次\n",
                static_cast<unsigned long long>(durMs / 1000),
                static_cast<unsigned long long>(sampleCount));
    if (cfg.enable_frame_time) {
        std::printf("[摘要] 帧时间: 卡顿 %llu 次 | 最差 %.1f ms | 空闲重置 %llu 次 | 重复/无法归属 %llu+%llu 条\n",
                    static_cast<unsigned long long>(frameCollector.stutterCount()),
                    frameCollector.maxFrameMs(),
                    static_cast<unsigned long long>(frameCollector.idleResets()),
                    static_cast<unsigned long long>(frameCollector.dedupSkipped()),
                    static_cast<unsigned long long>(frameCollector.unattributed()));
        // 提交侧覆盖情况：确实采到帧、却一条 submit_frame_ms 都没有，说明 DxgKrnl 的
        // Start 事件没到，CPU/GPU 归因不可用，必须显式提示，避免被当成「CPU 无压力」。
        if (frameCollector.frameCount() > 0 && frameCollector.submitRows() == 0) {
            std::printf("[warn] 未收到可配对的 PresentHistory_Start(171)，submit_frame_ms/"
                        "submit_to_present_ms 为空，CPU/GPU 归因不可用；详见 etw_diag_frametime.txt\n");
        }
        if (frameCollector.nonRenderFrames() > 0) {
            std::printf("[摘要] 帧流: 非渲染流（基线>250ms 或帧数<20）%llu 帧，未参与卡顿统计\n",
                        static_cast<unsigned long long>(frameCollector.nonRenderFrames()));
        }
    }
    if (cfg.enable_file_io_hotspot) {
        std::printf("[摘要] 文件IO: 事件 %llu 条 | 读写事件 %llu 条 | 关联到文件名 %llu 条\n",
                    static_cast<unsigned long long>(fileIoCollector.eventsSeen()),
                    static_cast<unsigned long long>(fileIoCollector.ioEvents()),
                    static_cast<unsigned long long>(fileIoCollector.matchedIo()));
    }
    std::printf("[摘要] IO: 峰值进程 %s (%.1f MB/s) | 磁盘队列峰值 %.1f\n",
                procMetrics.topIoProcess().empty() ? "(无)" : procMetrics.topIoProcess().c_str(),
                procMetrics.topIoMbps(),
                sysMetrics.peakDiskQueue());
    std::printf("[摘要] CPU: 峰值进程 %s (%.1f%%)\n",
                procMetrics.topCpuProcess().empty() ? "(无)" : procMetrics.topCpuProcess().c_str(),
                procMetrics.topCpuPct());
    if (cfg.enable_thermal) {
        if (thermalCollector.minCpuPerf() < 999.0)
            std::printf("[摘要] 散热: CPU频率最低 %.0f%%", thermalCollector.minCpuPerf());
        if (thermalCollector.maxCpuTemp() > 0)
            std::printf(" | CPU温度峰值 %.0f°C", thermalCollector.maxCpuTemp());
        if (thermalCollector.maxGpuTemp() > 0)
            std::printf(" | GPU温度峰值 %.0f°C", thermalCollector.maxGpuTemp());
        if (thermalCollector.minCpuPerf() < 999.0 || thermalCollector.maxCpuTemp() > 0 || thermalCollector.maxGpuTemp() > 0)
            std::printf("\n");
    }

    // 简易根因提示
    std::string hint = "未见明显瓶颈（详细结论请运行 analyze.py）";
    if (thermalCollector.minCpuPerf() < 90.0 && thermalCollector.minCpuPerf() > 0) {
        hint = "疑似散热降频/功耗墙（CPU 频率明显低于标称）";
    } else if (sysMetrics.peakDiskQueue() >= 8.0 && procMetrics.topIoMbps() > 1.0) {
        hint = "疑似磁盘 IO 争用（磁盘队列高 + " + procMetrics.topIoProcess() + " 高 IO）";
    } else if (procMetrics.topCpuPct() > 80.0) {
        hint = "疑似 CPU 争用（" + procMetrics.topCpuProcess() + " 高 CPU）";
    } else if (frameCollector.stutterCount() > 0) {
        hint = "有卡顿但 CPU/IO/散热不明显，可能 GPU/着色器或复合原因";
    }
    std::printf("[摘要] 初步提示: %s\n", hint.c_str());
    std::printf("        详细四选一结论: python analyze.py \"%s\"\n", outDir.c_str());
    std::printf("========================================\n");
    return 0;
}
