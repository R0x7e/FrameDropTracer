// window_focus.h - 窗口/焦点/显示模式采集（证明"游戏是否被踢出前台/模式变化"）
#pragma once

#include <string>
#include <cstdint>
#include <windows.h>

#include "writer.h"
#include "process_name_cache.h"

class WindowFocusCollector {
public:
    bool init(const std::string& filePath, ProcessNameCache* nameCache, std::string& err);
    void sample(uint64_t start100ns);
    void shutdown();
    void flush() { writer_.flush(); }

private:
    CsvWriter writer_;
    ProcessNameCache* name_cache_ = nullptr;

    // DwmIsCompositionEnabled（动态加载，避免链接依赖）
    HMODULE dwm_lib_ = nullptr;
    HRESULT (WINAPI* fn_dwm_is_composed_)(BOOL*) = nullptr;
};