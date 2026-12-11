// marker.h - 热键打点 + 退出热键
#pragma once

#include <string>
#include <atomic>
#include <functional>
#include <cstdint>
#include <windows.h>

#include "writer.h"

class Marker {
public:
    using QuitHandler = std::function<void()>;

    // markVk / quitVk 为 VK 虚拟键码。quitVk 为 0 则不注册退出热键。
    bool init(const std::string& filePath, uint32_t markVk, uint32_t quitVk,
              QuitHandler onQuit, std::string& err);
    void setStart(uint64_t start100ns) { start_ft_ = start100ns; }
    void shutdown();
    void flush() { writer_.flush(); }

private:
    void threadFunc();
    static DWORD WINAPI threadProc(LPVOID param);

    CsvWriter writer_;
    uint64_t start_ft_ = 0;
    uint32_t mark_vk_ = 0;
    uint32_t quit_vk_ = 0;
    QuitHandler on_quit_;
    HANDLE thread_ = nullptr;
    std::atomic<bool> running_{ false };
    std::atomic<DWORD> thread_id_{ 0 };   // 热键线程自己的 Win32 线程 ID
};
