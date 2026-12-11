// frame_time.cpp - 帧时间采集实现（含 CPU 提交 / GPU 呈现 归因）
#include "frame_time.h"

#include <algorithm>
#include <vector>
#include <string>

#include "util.h"
#include "etw_session.h"

namespace {

// DxgKrnl 中代表"帧已提交"与"帧已呈现"的事件 ID（见 provider 清单）
constexpr uint16_t kPresentHistoryStart = 0x00ab;  // PresentHistory::Start（CPU 提交）
constexpr uint16_t kPresentHistoryInfo  = 0x00ac;  // PresentHistory::Info（已呈现）
constexpr uint16_t kPresentInfo         = 0x00b8;  // Present::Info（兼容路径）

inline bool isSubmitEvent(uint16_t id) { return id == kPresentHistoryStart; }
inline bool isPresentEvent(uint16_t id) {
    return id == kPresentHistoryInfo || id == kPresentInfo;
}

inline double ticksToMs(uint64_t delta, uint64_t freq) {
    return static_cast<double>(delta) * 1000.0 / static_cast<double>(freq);
}

// 数值转字符串；不可用返回空串
inline std::string fmtMs(double ms, bool avail) {
    if (!avail) return "";
    return util::dstr(ms, "%.3f");
}

// 连续呈现流判据：帧数足够且基线中位数 ≤250ms（≥4fps）。
// 稀疏呈现（扫描器/托盘程序 2~500ms 不等的偶发 Present）不参与卡顿统计。
constexpr uint64_t kMinStreamFrames = 20;
constexpr double   kMaxRenderBaselineMs = 250.0;

} // namespace

bool FrameTimeCollector::init(const std::string& filePath, ProcessNameCache* nameCache, std::string& err) {
    name_cache_ = nameCache;
    err.clear();
    std::vector<std::string> header = {
        "elapsed_ms", "wallclock", "pid", "name",
        "frame_ms",            // 显示帧间隔（呈现->呈现，同一进程同一适配器）
        "submit_frame_ms",     // 提交帧间隔（Start->Start，CPU 节奏）
        "submit_to_present_ms",// 提交到呈现延迟（本帧 Start->本次 Info）
        "stutter"              // 相对自身基线明显离群且超过阈值下限
    };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }
    return true;
}

uint32_t FrameTimeCollector::resolvePid(PEVENT_RECORD rec, uint32_t key) {
    const uint32_t headerPid = rec->EventHeader.ProcessId;
    if (headerPid > 4) return headerPid;

    // 部分呈现事件（如 Present::Info）由 DWM/系统上下文上报，ETW 头里的 PID 为 0/4，
    // 真实进程在事件属性中。按候选属性名尝试一次并缓存结果。
    auto it = pid_prop_.find(key);
    if (it == pid_prop_.end()) {
        std::wstring found;
        for (const wchar_t* cand : { L"ProcessId", L"PresentProcessId", L"OwningProcessId", L"pid" }) {
            uint64_t v = 0;
            if (tdhx::getU64(rec, cand, &v) && v > 4) { found = cand; break; }
        }
        diag_.noteOnce(key | 0x80000000u,
                       "[DxgKrnl] " + tdhx::describe(rec) +
                       " -> headerPid=" + std::to_string(headerPid) +
                       " pidProp=" + (found.empty() ? std::string("none") : tdhx::w2u8(found)));
        it = pid_prop_.emplace(key, found).first;
    }
    if (it->second.empty()) return 0;

    uint64_t v = 0;
    if (!tdhx::getU64(rec, it->second.c_str(), &v) || v <= 4) return 0;
    return static_cast<uint32_t>(v);
}

uint32_t FrameTimeCollector::resolveStreamKey(PEVENT_RECORD rec, uint32_t key) {
    auto it = chain_prop_.find(key);
    if (it == chain_prop_.end()) {
        // PresentHistory 事件没有交换链标识，只有 hAdapter（适配器句柄）可用：
        // 同一进程的多显卡呈现可据此分成两条流；Present::Info(184) 无此字段，退化为按进程。
        std::wstring found;
        for (const wchar_t* cand : { L"hAdapter" }) {
            uint64_t v = 0;
            if (tdhx::getU64(rec, cand, &v) && v != 0) { found = cand; break; }
        }
        it = chain_prop_.emplace(key, found).first;
    }
    if (it->second.empty()) return 0;  // 该事件无适配器标识：每进程一条流

    uint64_t v = 0;
    if (!tdhx::getU64(rec, it->second.c_str(), &v)) return 0;
    uint32_t h = static_cast<uint32_t>((v >> 4) ^ (v >> 36));
    return h ? h : 1;
}

// PresentHistory 的 Token 指向该次呈现的令牌，Start 与 Info 相同，可用于精确配对。
// Present::Info(184) 没有该字段，此时返回 0，调用方回退到 FIFO 配对。
uint64_t FrameTimeCollector::readToken(PEVENT_RECORD rec, uint32_t key) {
    auto it = token_prop_.find(key);
    if (it == token_prop_.end()) {
        std::wstring found;
        uint64_t v = 0;
        if (tdhx::getU64(rec, L"Token", &v)) found = L"Token";
        it = token_prop_.emplace(key, found).first;
    }
    if (it->second.empty()) return 0;

    uint64_t v = 0;
    return tdhx::getU64(rec, it->second.c_str(), &v) ? v : 0;
}

void FrameTimeCollector::addTokenStart(uint64_t token, uint64_t ft, uint32_t pid) {
    (void)pid;  // 不再依赖 PID：Token 全局唯一，按时间顺序取最近一次未配对的提交
    auto& q = token_map_[token];
    q.push_back(TokenEntry{ ft });
    ++token_entries_;
    token_order_.push_back(token);

    // FIFO 淘汰：单条流最多保留 32 次未配对提交，全局条目数封顶
    while (q.size() > 32) { q.pop_front(); --token_entries_; }
    while (token_entries_ > kMaxTokens && !token_order_.empty()) {
        uint64_t k = token_order_.front();
        token_order_.pop_front();
        auto it = token_map_.find(k);
        if (it == token_map_.end()) continue;
        if (!it->second.empty()) { it->second.pop_front(); --token_entries_; }
        if (it->second.empty()) token_map_.erase(it);
    }
}

bool FrameTimeCollector::takeTokenStart(uint64_t token, uint64_t beforeFt, uint64_t* outFt) {
    auto it = token_map_.find(token);
    if (it == token_map_.end()) return false;
    auto& q = it->second;
    // 取最早一个「早于本次呈现」的提交；跨缓冲区乱序时丢弃过期项
    while (!q.empty()) {
        TokenEntry e = q.front();
        q.pop_front();
        --token_entries_;
        if (e.ft <= beforeFt) {
            if (outFt) *outFt = e.ft;
            if (q.empty()) token_map_.erase(it);
            return true;
        }
    }
    token_map_.erase(it);
    return false;
}

void FrameTimeCollector::updateBaseline(StreamState& st) {
    if (st.recent_frames.size() < 8) return;
    if (++st.since_recalc < 16 && st.base_median_ms > 0.0) return;

    std::vector<double> v(st.recent_frames.begin(), st.recent_frames.end());
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    st.base_median_ms = v[v.size() / 2];
    st.since_recalc = 0;
    st.qualified = isRenderStream(st);
}

bool FrameTimeCollector::isRenderStream(const StreamState& st) {
    return st.frames_in_stream >= kMinStreamFrames &&
           st.base_median_ms > 0.0 && st.base_median_ms <= kMaxRenderBaselineMs;
}

void FrameTimeCollector::dumpIdStats() {
    if (id_stats_.empty()) return;
    std::string s;
    for (const auto& kv : id_stats_) {
        const uint32_t id = kv.first >> 16;
        const uint32_t ver = kv.first & 0xFFFF;
        s += "id=" + std::to_string(id) + " ver=" + std::to_string(ver) +
             " seen=" + std::to_string(kv.second.seen) +
             " submit=" + std::to_string(kv.second.submit) +
             " present=" + std::to_string(kv.second.present) +
             " pid_dropped=" + std::to_string(kv.second.dropped_pid) + "; ";
    }
    s += "| token_matched=" + std::to_string(token_hits_) +
         " token_unmatched=" + std::to_string(token_miss_);
    diag_.noteOnce(0xFFFFFFFEu, "[DxgKrnl] 逐事件统计: " + s);
}

void FrameTimeCollector::onEvent(PEVENT_RECORD rec) {
    if (!rec) return;
    if (!IsEqualGUID(rec->EventHeader.ProviderId, GUID_DxgKrnl)) return;

    const uint16_t id = rec->EventHeader.EventDescriptor.Id;
    if (!isSubmitEvent(id) && !isPresentEvent(id)) return;

    const uint64_t ft = static_cast<uint64_t>(rec->EventHeader.TimeStamp.QuadPart);
    const uint32_t evkey = (static_cast<uint32_t>(id) << 16) | rec->EventHeader.EventDescriptor.Version;
    IdStat& stat = id_stats_[evkey];
    ++stat.seen;

    const uint64_t token = readToken(rec, evkey);

    // ---- 提交事件：只登记 Token 时间戳（PID 可能为 0，不做归属）----
    if (isSubmitEvent(id)) {
        ++stat.submit;
        if (token) {
            addTokenStart(token, ft, 0);
        }
        // 流内 FIFO 仅在 PID 可知时维护（无 Token 的老系统回退路径）
        const uint32_t pid0 = resolvePid(rec, evkey);
        if (pid0 == 0) { ++stat.dropped_pid; }  // 提交事件不是帧，不计入「无法归属帧」
        if (pid0 != 0) {
            const uint64_t key0 = (static_cast<uint64_t>(pid0) << 32) | resolveStreamKey(rec, evkey);
            StreamState& st0 = streams_[key0];
            st0.last_start_ft = ft;
            st0.has_start = true;
            if (st0.pending_starts.size() >= 8) st0.pending_starts.pop_front();
            st0.pending_starts.push_back(ft);
        }
        return;
    }

    // ---- 呈现事件 ----
    ++stat.present;
    const uint32_t pid = resolvePid(rec, evkey);
    if (pid == 0) { ++stat.dropped_pid; ++unattributed_; return; }

    if (streams_.size() > 4096) streams_.clear();  // 极端情况下的内存封顶
    const uint32_t streamKey = resolveStreamKey(rec, evkey);
    const uint64_t key = (static_cast<uint64_t>(pid) << 32) | streamKey;
    StreamState& st = streams_[key];

    if (st.has_info) {
        if (ft < st.last_info_ft) return;  // 跨缓冲区乱序，丢弃
        const uint64_t minGap = perf_freq_ / 1000;  // 1ms
        if (ft <= st.last_info_ft + minGap) { ++dedup_skipped_; return; }
    }

    // 本帧的提交时刻：Token 全局配优先，其次流内 FIFO
    uint64_t frameStartFt = 0;
    bool haveFrameStart = false;
    double latencyMs = 0.0;
    bool haveLatency = false;

    if (token) {
        uint64_t s = 0;
        if (takeTokenStart(token, ft, &s)) {
            frameStartFt = s;
            haveFrameStart = true;
            ++token_hits_;
            const double d = ticksToMs(ft - s, perf_freq_);
            if (d <= idle_reset_ms_) { latencyMs = d; haveLatency = true; }
        } else {
            ++token_miss_;
        }
    }
    while (!haveFrameStart && !st.pending_starts.empty()) {
        const uint64_t s = st.pending_starts.front();
        st.pending_starts.pop_front();
        if (s > ft) continue;
        frameStartFt = s;
        haveFrameStart = true;
        const double d = ticksToMs(ft - s, perf_freq_);
        if (d <= idle_reset_ms_) { latencyMs = d; haveLatency = true; }
    }

    // 每流空闲阈值：慢速刷新流掉一帧不应被当成「应用空闲」
    const double idleLimit = std::max(idle_reset_ms_,
                                     st.base_median_ms > 0.0 ? st.base_median_ms * 4.0 : 0.0);

    double frameMs = 0.0;
    bool haveFrame = false;
    bool idleReset = false;

    if (st.has_info) {
        frameMs = ticksToMs(ft - st.last_info_ft, perf_freq_);
        if (frameMs > idleLimit) {
            // 应用空闲（最小化/无动画）：重开一轮，不输出该帧
            idleReset = true;
            ++idle_resets_;
            st.pending_starts.clear();
            st.has_start = false;
            st.has_submit_interval = false;
            st.last_submit_interval_ms = 0.0;
            st.recent_frames.clear();
            st.base_median_ms = 0.0;
            st.since_recalc = 0;
            st.frames_in_stream = 0;
            st.qualified = false;
            st.has_frame_start = false;
        } else {
            haveFrame = true;
        }
    }

    // 提交节奏：本帧 Start − 上一帧 Start（呈现侧计算，Start 事件 PID 为 0 也能得出）
    if (haveFrame && haveFrameStart && st.has_frame_start && frameStartFt > st.last_frame_start_ft) {
        st.last_submit_interval_ms = ticksToMs(frameStartFt - st.last_frame_start_ft, perf_freq_);
        st.has_submit_interval = true;
    } else if (haveFrame && !haveFrameStart) {
        st.has_submit_interval = false;
    }
    // 空闲重置后不继承上一轮起点：否则空闲间隔会被算进下一帧的「提交间隔」
    if (!idleReset) {
        if (haveFrameStart) {
            st.last_frame_start_ft = frameStartFt;
            st.has_frame_start = true;
        }
    }

    if (haveFrame) {
        ++frame_count_;
        ++st.frames_in_stream;
        st.recent_frames.push_back(frameMs);
        if (st.recent_frames.size() > 64) st.recent_frames.pop_front();
        updateBaseline(st);
    }

    // 卡顿：仅对「连续呈现流」判定，避免扫描器/托盘程序的稀疏呈现造成假卡顿
    const bool qualified = st.qualified || isRenderStream(st);
    const double baseline = st.base_median_ms > 0.0 ? st.base_median_ms * stutter_ratio_ : 0.0;
    const bool stutter = haveFrame && qualified &&
                         frameMs > std::max(static_cast<double>(stutter_ms_), baseline);
    if (stutter) ++stutter_count_;
    if (haveFrame && qualified && frameMs > max_frame_ms_) max_frame_ms_ = frameMs;
    if (haveFrame && frameMs > max_any_ms_) max_any_ms_ = frameMs;
    if (haveFrame && !qualified) ++nonrender_frames_;

    st.last_info_ft = ft;
    st.has_info = true;
    st.last_info_id = id;

    if (!haveFrame) return;  // 首帧/空闲后首帧无显示帧间隔

    if (st.has_submit_interval) ++submit_rows_;

    std::vector<std::string> cells;
    cells.push_back(std::to_string(util::elapsedMs(ft, start_ft_)));
    cells.push_back(util::formatWallclock(ft));
    cells.push_back(std::to_string(pid));
    cells.push_back(name_cache_ ? name_cache_->get(pid) : std::string());
    cells.push_back(fmtMs(frameMs, true));
    cells.push_back(fmtMs(st.last_submit_interval_ms, st.has_submit_interval));
    cells.push_back(fmtMs(latencyMs, haveLatency));
    cells.push_back(stutter ? "1" : "0");
    writer_.writeRow(cells);
}

void FrameTimeCollector::shutdown() {
    dumpIdStats();
    writer_.close();
}
