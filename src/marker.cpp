// marker.cpp - 热键实现
#include "marker.h"

#include <vector>
#include <string>

#include "util.h"

namespace {
constexpr int kMarkId = 1;
constexpr int kQuitId = 2;
}

bool Marker::init(const std::string& filePath, uint32_t markVk, uint32_t quitVk,
                  QuitHandler onQuit, std::string& err) {
    mark_vk_ = markVk;
    quit_vk_ = quitVk;
    on_quit_ = std::move(onQuit);
    err.clear();

    std::vector<std::string> header = { "elapsed_ms", "wallclock", "note" };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }

    running_.store(true);
    thread_ = CreateThread(nullptr, 0, &Marker::threadProc, this, 0, nullptr);
    if (!thread_) {
        running_.store(false);
        err = "热键线程创建失败";
        return false;
    }
    return true;
}

DWORD WINAPI Marker::threadProc(LPVOID param) {
    static_cast<Marker*>(param)->threadFunc();
    return 0;
}

void Marker::threadFunc() {
    // 记录本线程 Win32 线程 ID（供 shutdown 投递 WM_QUIT，跨线程模型可移植）
    thread_id_.store(GetCurrentThreadId());

    // 热键需要消息循环，注册在消费 WM_HOTKEY 的同一线程。
    if (mark_vk_) RegisterHotKey(nullptr, kMarkId, MOD_NOREPEAT, mark_vk_);
    if (quit_vk_) RegisterHotKey(nullptr, kQuitId, MOD_NOREPEAT, quit_vk_);

    MSG msg;
    while (running_.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_HOTKEY) {
            if (msg.wParam == kMarkId) {
                uint64_t now = util::nowFileTime100ns();
                std::vector<std::string> cells;
                cells.push_back(std::to_string(util::elapsedMs(now, start_ft_)));
                cells.push_back(util::formatWallclock(now));
                cells.push_back("mark");
                writer_.writeRow(cells);
            } else if (msg.wParam == kQuitId) {
                if (on_quit_) on_quit_();
            }
        }
    }

    if (mark_vk_) UnregisterHotKey(nullptr, kMarkId);
    if (quit_vk_) UnregisterHotKey(nullptr, kQuitId);
}

void Marker::shutdown() {
    running_.store(false);
    // 向消息循环投递一条退出消息，使其结束 GetMessage 阻塞
    if (thread_) {
        DWORD tid = thread_id_.load();
        if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
        // 有界等待：热键线程异常（消息队列被占用/GetMessage 不返回）时不再无限阻塞
        if (WaitForSingleObject(thread_, 3000) == WAIT_OBJECT_0) {
            CloseHandle(thread_);
            thread_ = nullptr;
            writer_.close();
        }
        // 超时则保留线程与写句柄（进程即将退出），避免正在写的行被截断
        return;
    }
    writer_.close();
}
