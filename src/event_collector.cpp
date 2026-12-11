// event_collector.cpp - 进程事件采集实现
#include "event_collector.h"

#include <vector>
#include <string>

#include "util.h"
#include "etw_session.h"

bool EventCollector::init(const std::string& filePath, ProcessNameCache* nameCache, std::string& err) {
    name_cache_ = nameCache;
    err.clear();
    std::vector<std::string> header = { "elapsed_ms", "wallclock", "event_type", "pid", "name" };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }
    return true;
}

void EventCollector::onEvent(PEVENT_RECORD rec) {
    if (!rec) return;
    if (!IsEqualGUID(rec->EventHeader.ProviderId, GUID_KernelProcess)) return;

    uint16_t id = rec->EventHeader.EventDescriptor.Id;
    if (id != 1 && id != 2) return;   // 1=start, 2=end

    uint32_t pid = rec->EventHeader.ProcessId;
    uint64_t ft = static_cast<uint64_t>(rec->EventHeader.TimeStamp.QuadPart);

    std::vector<std::string> cells;
    cells.push_back(std::to_string(util::elapsedMs(ft, start_ft_)));
    cells.push_back(util::formatWallclock(ft));
    cells.push_back(id == 1 ? "start" : "end");
    cells.push_back(std::to_string(pid));
    cells.push_back(name_cache_ ? name_cache_->get(pid) : std::string());
    writer_.writeRow(cells);
}

void EventCollector::shutdown() {
    writer_.close();
}
