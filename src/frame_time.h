// frame_time.h - ETW 帧时间采集（DxgKrnl Present）+ CPU/GPU 归因
//
// 事件配对策略（v2，依据 2026-12-11 实机数据修正）：
//   - 提交事件 PresentHistory_Start(171) 与呈现事件 PresentHistory_Info(172) 的
//     **PID 与 hAdapter 归属并不总是相同**（实机 30 分钟采集里 submit_frame_ms 全为空，
//     说明按 (PID, hAdapter) 分流的 Start 与 Info 落在了不同的 StreamState）。
//     因此改为按事件自带的 Token **全局配对**：Start 到达时记入全局 Token 表，
//     Info 到达时用同一 Token 取出提交时刻，与 PID/适配器无关。
//   - 提交节奏（submit_frame_ms）也改为在呈现侧计算：
//     本帧起点(Start) − 上一帧起点(Start)，即使 Start 事件的 PID 为 0 也能得出。
//   - 呈现间隔超过「每流空闲阈值」视为应用空闲（最小化/无动画），重开一轮统计。
//     阈值 = max(frame_idle_reset_ms, 该流基线中位数 × 4)：2Hz 的 webview 流
//     掉一帧是 1054ms，不应被当成空闲而掩盖真实掉帧。
//   - 卡顿判定 = 相对该流自身基线的离群值，且要求该流「有资格」：
//     已见 ≥20 帧且基线中位数 ≤250ms（即 ≥4fps 的连续呈现流）。非渲染进程
//     （扫描器/托盘程序）的稀疏呈现不再被判为卡顿——实机数据里 ScanSentinel.exe
//     曾以 262 帧产生 239 次「卡顿」，占全部卡顿的 70%。
//   - 同一时刻 1ms 内的重复呈现事件（内核与呈现路径重复上报）只计一次。
#pragma once

#include <string>
#include <vector>
#include <deque>
#include <map>
#include <unordered_map>
#include <cstdint>
#include <windows.h>
#include <evntcons.h>

#include "writer.h"
#include "process_name_cache.h"
#include "tdh_util.h"

class FrameTimeCollector {
public:
    bool init(const std::string& filePath, ProcessNameCache* nameCache, std::string& err);
    void setStart(uint64_t start100ns) { start_ft_ = start100ns; }
    void setPerfFreq(uint64_t freq) { perf_freq_ = freq ? freq : 10000000ULL; }

    // 采集行为参数
    void setOptions(double idleResetMs, uint32_t stutterMs, double stutterRatio) {
        idle_reset_ms_ = idleResetMs > 0 ? idleResetMs : 1000.0;
        stutter_ms_ = stutterMs ? stutterMs : 20;
        stutter_ratio_ = stutterRatio > 0 ? stutterRatio : 3.0;
    }
    void setDiagFile(const std::string& path) { diag_.open(path); }

    void onEvent(PEVENT_RECORD rec);
    void shutdown();
    void flush() { writer_.flush(); }

    // 供退出摘要
    uint64_t stutterCount() const { return stutter_count_; }
    // 最差帧：优先取连续呈现流；若整段采集没有流达到资格（如极短运行），退回全部帧
    double maxFrameMs() const { return max_frame_ms_ > 0.0 ? max_frame_ms_ : max_any_ms_; }
    uint64_t frameCount() const { return frame_count_; }
    uint64_t idleResets() const { return idle_resets_; }
    uint64_t unattributed() const { return unattributed_; }
    uint64_t dedupSkipped() const { return dedup_skipped_; }
    // 非渲染流（基线 > 250ms 或帧数不足）的帧数与被忽略的卡顿计数
    uint64_t nonRenderFrames() const { return nonrender_frames_; }
    uint64_t submitRows() const { return submit_rows_; }
    uint64_t tokenHits() const { return token_hits_; }
    uint64_t tokenMisses() const { return token_miss_; }

private:
    // 单条呈现流（同一进程的同一适配器）的状态
    struct StreamState {
        uint64_t last_info_ft = 0;            // 最近一次呈现事件时间戳
        uint64_t last_start_ft = 0;           // 最近一次提交事件时间戳（按流内 Start）
        uint64_t last_frame_start_ft = 0;     // 上一帧的提交时间戳（提交节奏基准）
        uint16_t last_info_id = 0;            // 上一帧的呈现事件 ID（用于去重）
        double   last_submit_interval_ms = 0.0;
        bool     has_info = false;
        bool     has_start = false;
        bool     has_frame_start = false;
        bool     has_submit_interval = false;
        std::deque<uint64_t> pending_starts;  // 无 Token 时的 FIFO 配对（上限 8）
        std::deque<double> recent_frames;     // 近期非空闲帧间隔（上限 64），用于基线
        double   base_median_ms = 0.0;
        int      since_recalc = 0;
        uint64_t frames_in_stream = 0;        // 该流已见帧数（含未输出帧）
        bool     qualified = false;           // 是否为「连续呈现流」
    };

    // 全局 Token 表：Token -> 该 Token 的待配对提交时刻（同一 Token 可能被复用）
    struct TokenEntry { uint64_t ft = 0; };
    static constexpr size_t kMaxTokens = 8192;

    uint32_t resolvePid(PEVENT_RECORD rec, uint32_t key);
    uint32_t resolveStreamKey(PEVENT_RECORD rec, uint32_t key);
    uint64_t readToken(PEVENT_RECORD rec, uint32_t key);
    static void updateBaseline(StreamState& st);
    static bool isRenderStream(const StreamState& st);
    void addTokenStart(uint64_t token, uint64_t ft, uint32_t pid);
    bool takeTokenStart(uint64_t token, uint64_t beforeFt, uint64_t* outFt);
    void dumpIdStats();

    std::unordered_map<uint32_t, std::wstring> pid_prop_;    // (id,ver) -> PID 属性名（空=无）
    std::unordered_map<uint32_t, std::wstring> chain_prop_;  // (id,ver) -> 适配器属性名
    std::unordered_map<uint32_t, std::wstring> token_prop_;  // (id,ver) -> Token 属性名
    std::unordered_map<uint64_t, StreamState> streams_;

    std::unordered_map<uint64_t, std::deque<TokenEntry>> token_map_;
    std::deque<uint64_t> token_order_;   // 淘汰顺序（同一 key 可能重复出现）
    size_t token_entries_ = 0;

    // 每个 (EventId, Version) 的到达统计，写入 etw_diag_frametime.txt
    struct IdStat { uint64_t seen = 0, submit = 0, present = 0, dropped_pid = 0; };
    std::map<uint32_t, IdStat> id_stats_;

    CsvWriter writer_;
    EtwDiag diag_;
    ProcessNameCache* name_cache_ = nullptr;
    uint64_t start_ft_ = 0;
    uint64_t perf_freq_ = 10000000;  // ticks/秒（默认系统时间 100ns）

    double   idle_reset_ms_ = 1000.0;
    uint32_t stutter_ms_ = 20;
    double   stutter_ratio_ = 3.0;

    uint64_t stutter_count_ = 0;
    uint64_t frame_count_ = 0;
    uint64_t idle_resets_ = 0;
    uint64_t unattributed_ = 0;
    uint64_t dedup_skipped_ = 0;
    uint64_t nonrender_frames_ = 0;
    uint64_t submit_rows_ = 0;
    uint64_t token_hits_ = 0;
    uint64_t token_miss_ = 0;
    double   max_frame_ms_ = 0.0;
    double   max_any_ms_ = 0.0;    // 全部帧的最差值（含非渲染流），仅作兜底
};
