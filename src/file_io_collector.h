// file_io_collector.h - 文件级 IO 热点采集（ETW Microsoft-Windows-Kernel-File）
#pragma once

#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <mutex>
#include <cstdint>
#include <windows.h>
#include <evntcons.h>

#include "writer.h"
#include "process_name_cache.h"
#include "tdh_util.h"

class FileIoCollector {
public:
    // topN：每次冲刷窗口输出的热点文件数
    bool init(const std::string& filePath, ProcessNameCache* nameCache,
              uint32_t topN, std::string& err);

    // 事件元数据自诊断输出（可选）。首次遇到某事件 ID/版本时记录其字段名。
    void setDiagFile(const std::string& path) { diag_.open(path); }

    void onEvent(PEVENT_RECORD rec);

    // 由主循环周期调用（约每 5s），把累计的 (pid, 文件) 读写字节 Top-N 写入 CSV。
    // windowEnd100ns 为本次窗口结束时刻：CSV 的 elapsed_ms 记录窗口**起始**时刻，
    // 使热点行与采样数据落在同一时间段（旧实现用冲刷时刻，末尾会把整段汇总贴到最后一刻）。
    void flushHotspots(uint64_t start100ns, uint64_t windowEnd100ns);

    void shutdown();
    void flush() { writer_.flush(); }

    // 诊断计数（ETW 线程写，etw.stop() 之后读取）
    uint64_t eventsSeen() const { return events_seen_; }
    uint64_t ioEvents() const { return io_events_; }
    uint64_t matchedIo() const { return matched_io_; }      // 成功关联到文件名的 IO 事件
    uint64_t unknownEvents() const { return unknown_events_; }

private:
    enum class Kind : uint8_t { Unknown, Name, Read, Write };

    // 事件形状：按 (EventId, Version) 解析一次后复用，避免逐事件查元数据
    struct Shape {
        Kind        kind = Kind::Unknown;
        std::wstring nameProp;            // 文件名属性名（FileName）
        std::wstring sizeProp;            // IO 字节数属性名（本机为 IOSize）
        std::wstring objProp;             // 文件对象标识属性（FileKey / FileObject）
        USHORT      nameInType = 0;
        bool        nameInTypeKnown = false;
        std::string note;                 // 诊断说明
    };

    Shape resolveShape(PEVENT_RECORD rec);
    const Shape& shapeFor(PEVENT_RECORD rec);

    struct Agg {
        uint64_t read_bytes = 0;
        uint64_t write_bytes = 0;
        uint64_t count = 0;
    };

    // FileObject -> 文件名（仅 ETW 回调线程访问，无需加锁）
    std::unordered_map<uint64_t, std::wstring> obj_to_name_;
    std::deque<uint64_t> obj_order_;   // 淘汰顺序（FIFO），避免达到上限时整表清空
    // pid -> (文件 -> 聚合)，ETW 线程写、主线程 flush 读，需加锁
    std::unordered_map<uint32_t, std::unordered_map<std::wstring, Agg>> aggs_;
    std::mutex aggs_mtx_;
    size_t total_entries_ = 0;  // 由 aggs_mtx_ 保护
    uint64_t window_start_ft_ = 0;  // 当前聚合窗口的起始时刻（仅主线程访问）

    // (EventId<<16 | Version) -> 形状（仅 ETW 回调线程访问）
    std::unordered_map<uint32_t, Shape> shapes_;

    // \Device\HarddiskVolumeN -> 盘符 映射（NT 路径转 DOS 路径）
    std::unordered_map<std::wstring, std::wstring> volume_map_;

    CsvWriter writer_;
    EtwDiag diag_;
    ProcessNameCache* name_cache_ = nullptr;
    uint32_t top_n_ = 100;

    uint32_t self_pid_ = 0;              // 工具自身 PID，过滤自我反馈

    uint64_t events_seen_ = 0;
    uint64_t io_events_ = 0;
    uint64_t matched_io_ = 0;
    uint64_t unknown_events_ = 0;
};
