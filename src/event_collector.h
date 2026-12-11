// event_collector.h - ETW 进程创建/退出事件采集
#pragma once

#include <string>
#include <cstdint>
#include <windows.h>
#include <evntcons.h>

#include "writer.h"
#include "process_name_cache.h"

class EventCollector {
public:
    bool init(const std::string& filePath, ProcessNameCache* nameCache, std::string& err);
    void setStart(uint64_t start100ns) { start_ft_ = start100ns; }
    void onEvent(PEVENT_RECORD rec);
    void shutdown();
    void flush() { writer_.flush(); }

private:
    CsvWriter writer_;
    ProcessNameCache* name_cache_ = nullptr;
    uint64_t start_ft_ = 0;
};
