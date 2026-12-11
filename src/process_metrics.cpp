// process_metrics.cpp - 进程级指标采集实现
#include "process_metrics.h"

#include <psapi.h>
#include <cstdio>
#include <algorithm>

#include "util.h"

namespace {

inline uint64_t ft2u(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

struct ProcSample {
    uint32_t pid = 0;
    uint32_t threads = 0;
    std::string name;       // 短名（szExeFile）
    std::string path;       // 全路径
    double cpu_pct = 0.0;   // 单核基准（可 >100）
    double working_set_kb = 0.0;
    double private_kb = 0.0;
    double io_read_bps = 0.0;
    double io_write_bps = 0.0;
    double page_faults_per_sec = 0.0;
    uint64_t create_time = 0;
    uint64_t kernel_time = 0;
    uint64_t user_time = 0;
    uint64_t read_bytes = 0;
    uint64_t write_bytes = 0;
    uint64_t page_fault_count = 0;
    bool is_focus = false;
};

inline std::string basename(const std::string& p) {
    size_t s = p.find_last_of("\\/");
    return s == std::string::npos ? p : p.substr(s + 1);
}

} // namespace

bool ProcessMetricsCollector::init(const Config& cfg, const std::string& filePath,
                                   ProcessNameCache* nameCache, std::string& err) {
    cfg_ = cfg;
    name_cache_ = nameCache;
    self_pid_ = GetCurrentProcessId();
    err.clear();

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    num_cores_ = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;

    for (auto& f : cfg_.focus_processes) focus_.push_back(f);

    std::vector<std::string> header = {
        "elapsed_ms", "wallclock", "pid", "name", "path",
        "cpu_pct", "working_set_kb", "private_kb",
        "io_read_bps", "io_write_bps", "page_faults_per_sec", "threads", "is_focus"
    };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }
    return true;
}

void ProcessMetricsCollector::sample(uint64_t start100ns) {
    uint64_t now = util::nowFileTime100ns();

    // 枚举所有进程
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    std::vector<ProcSample> procs;
    std::unordered_map<uint32_t, std::string> nameMap;

    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            uint32_t pid = pe.th32ProcessID;
            ProcSample ps;
            ps.pid = pid;
            ps.threads = pe.cntThreads;
            ps.name = util::w2u8(pe.szExeFile);

            std::string lname = util::toLower(ps.name);
            for (const auto& f : focus_) {
                if (lname == f) { ps.is_focus = true; break; }
            }

            // 打开进程获取性能/内存/路径
            bool haveFull = false;
            HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (h) haveFull = true;
            else h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);

            if (h) {
                FILETIME ct, et, kt, ut;
                if (GetProcessTimes(h, &ct, &et, &kt, &ut)) {
                    ps.create_time = ft2u(ct);
                    ps.kernel_time = ft2u(kt);
                    ps.user_time = ft2u(ut);
                }
                IO_COUNTERS io;
                if (GetProcessIoCounters(h, &io)) {
                    ps.read_bytes = io.ReadTransferCount;
                    ps.write_bytes = io.WriteTransferCount;
                }
                if (haveFull) {
                    // 先清零：精简/兼容环境下 GetProcessMemoryInfo 可能不填 EX 扩展字段，
                    // 未初始化会读到栈上垃圾值。
                    PROCESS_MEMORY_COUNTERS_EX pmc = {};
                    pmc.cb = sizeof(pmc);
                    if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
                        ps.working_set_kb = (double)pmc.WorkingSetSize / 1024.0;
                        ps.private_kb = (double)pmc.PrivateUsage / 1024.0;
                        ps.page_fault_count = (uint64_t)pmc.PageFaultCount;
                    }
                }
                wchar_t path[MAX_PATH] = { 0 };
                DWORD sz = MAX_PATH;
                if (QueryFullProcessImageNameW(h, 0, path, &sz)) {
                    ps.path = util::w2u8(path);
                }
                CloseHandle(h);
            }

            nameMap[pid] = ps.name;
            procs.push_back(std::move(ps));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    // 更新名称缓存（供事件/帧时间模块使用）
    if (name_cache_) name_cache_->setAll(std::move(nameMap));

    // 计算差值（CPU%、IO 速率）
    std::vector<ProcSample> rows;
    rows.reserve(procs.size());

    for (auto& ps : procs) {
        auto it = prev_.find(ps.pid);
        bool ok = (it != prev_.end() && it->second.create_time == ps.create_time);

        uint64_t cpuDelta = 0, readDelta = 0, writeDelta = 0, pfDelta = 0;
        uint64_t wallDelta100ns = 0;

        if (ok) {
            const Prev& p = it->second;
            uint64_t kd = (ps.kernel_time >= p.kernel_time) ? (ps.kernel_time - p.kernel_time) : 0;
            uint64_t ud = (ps.user_time >= p.user_time) ? (ps.user_time - p.user_time) : 0;
            cpuDelta = kd + ud;
            readDelta = (ps.read_bytes >= p.read_bytes) ? (ps.read_bytes - p.read_bytes) : 0;
            writeDelta = (ps.write_bytes >= p.write_bytes) ? (ps.write_bytes - p.write_bytes) : 0;
            pfDelta = (ps.page_fault_count >= p.page_fault_count) ? (ps.page_fault_count - p.page_fault_count) : 0;
            wallDelta100ns = (now >= last_wall_) ? (now - last_wall_) : 0;
        }

        if (wallDelta100ns > 0) {
            double wallSecD = (double)wallDelta100ns / 10000000.0;
            // cpuDelta 与 wallDelta100ns 均为 100ns 单位，
            // 单核 CPU% = cpuDelta / wallDelta100ns * 100
            ps.cpu_pct = (double)cpuDelta / (double)wallDelta100ns * 100.0;
            ps.io_read_bps = (double)readDelta / wallSecD;
            ps.io_write_bps = (double)writeDelta / wallSecD;
            ps.page_faults_per_sec = (double)pfDelta / wallSecD;
        }

        // 更新会话级峰值（排除工具自身）
        if (ps.pid != self_pid_ && !ps.name.empty()) {
            double io_mbps = (ps.io_read_bps + ps.io_write_bps) / 1048576.0;
            if (io_mbps > top_io_mbps_) { top_io_mbps_ = io_mbps; top_io_name_ = ps.name; }
            if (ps.cpu_pct > top_cpu_pct_) { top_cpu_pct_ = ps.cpu_pct; top_cpu_name_ = ps.name; }
        }

        Prev p;
        p.create_time = ps.create_time;
        p.kernel_time = ps.kernel_time;
        p.user_time = ps.user_time;
        p.read_bytes = ps.read_bytes;
        p.write_bytes = ps.write_bytes;
        p.page_fault_count = ps.page_fault_count;
        prev_[ps.pid] = p;

        rows.push_back(std::move(ps));
    }
    last_wall_ = now;

    // 综合 CPU + IO 排序，取 top N
    std::sort(rows.begin(), rows.end(), [](const ProcSample& a, const ProcSample& b) {
        double sa = a.cpu_pct + (a.io_read_bps + a.io_write_bps) / 1e6;
        double sb = b.cpu_pct + (b.io_read_bps + b.io_write_bps) / 1e6;
        return sa > sb;
    });

    uint32_t n = cfg_.top_n_processes ? cfg_.top_n_processes : 40;
    if (rows.size() > n) rows.resize(n);

    std::string wall = util::formatWallclock(now);
    std::string el = std::to_string(util::elapsedMs(now, start100ns));

    for (const auto& ps : rows) {
        std::vector<std::string> cells;
        cells.push_back(el);
        cells.push_back(wall);
        cells.push_back(std::to_string(ps.pid));
        cells.push_back(ps.name);
        cells.push_back(ps.path);
        cells.push_back(util::dstr(ps.cpu_pct));
        cells.push_back(util::dstr(ps.working_set_kb));
        cells.push_back(util::dstr(ps.private_kb));
        cells.push_back(util::dstr(ps.io_read_bps, "%.1f"));
        cells.push_back(util::dstr(ps.io_write_bps, "%.1f"));
        cells.push_back(util::dstr(ps.page_faults_per_sec, "%.1f"));
        cells.push_back(std::to_string(ps.threads));
        cells.push_back(ps.is_focus ? "1" : "0");
        writer_.writeRow(cells);
    }
}

void ProcessMetricsCollector::shutdown() {
    writer_.close();
}
