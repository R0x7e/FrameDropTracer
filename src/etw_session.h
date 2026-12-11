// etw_session.h - ETW 实时会话封装（供进程事件与帧时间共用）
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <guiddef.h>
#include <string>
#include <vector>
#include <atomic>
#include <functional>
#include <cstdint>

// 需要启用的 provider 描述。
struct ProviderEnable {
    GUID     guid;
    uint64_t any_keyword = 0;
    uint64_t all_keyword = 0;
    UCHAR    level = TRACE_LEVEL_VERBOSE;
};

// 常用的 provider GUID。
// Microsoft-Windows-Kernel-Process
static const GUID GUID_KernelProcess = {
    0x22fb2cd6, 0x0e7b, 0x422b, { 0xa0, 0xc7, 0x2f, 0xad, 0x1f, 0xd0, 0xe7, 0x16 } };
// Microsoft-Windows-DxgKrnl
static const GUID GUID_DxgKrnl = {
    0x802ec45a, 0x1e99, 0x4b83, { 0x99, 0x20, 0x87, 0xc9, 0x82, 0x77, 0xba, 0x9d } };
// Microsoft-Windows-Kernel-File
static const GUID GUID_KernelFile = {
    0xedd08927, 0x9cc4, 0x4e65, { 0xb9, 0x70, 0xc2, 0x56, 0x0f, 0xb5, 0xc2, 0x89 } };

class EtwSession {
public:
    using Callback = std::function<void(PEVENT_RECORD)>;

    EtwSession() = default;
    ~EtwSession() { stop(); }
    EtwSession(const EtwSession&) = delete;
    EtwSession& operator=(const EtwSession&) = delete;

    // 启动会话并启用 providers。失败时返回 false 并填充 err。
    bool start(const std::wstring& sessionName,
               const std::vector<ProviderEnable>& providers,
               std::string& err);

    void setCallback(Callback cb) { cb_ = std::move(cb); }

    void stop();

    bool running() const { return running_.load(); }

    // 非致命告警（provider 启用失败、时钟频率异常等），调用方在成功后读取展示。
    const std::string& warnings() const { return warnings_; }

    // 最近一次启动失败的结构化描述（阶段 + 错误码）。
    const std::string& lastError() const { return last_error_; }

    // 会话时钟频率（ticks/秒）。系统时间时钟 = 10,000,000（100ns）。
    // 供帧时间等按 PerfFreq 换算，避免硬编码 /10000 在 QPC 时钟下出错。
    uint64_t perfFreq() const { return perf_freq_; }

    // 停止超时（毫秒）：消费线程超过该时间未退出则放弃等待并跳过资源释放，
    // 避免进程永久挂起（真实环境曾出现 CloseTrace 后 ProcessTrace 不返回的情况）。
    void setStopTimeoutMs(uint32_t ms) { stop_timeout_ms_ = ms ? ms : 5000; }

    // 停止耗时（毫秒），供调用方打印诊断
    uint32_t lastStopMs() const { return last_stop_ms_; }

private:
    static EtwSession* s_instance_;
    static void WINAPI recordCallback(PEVENT_RECORD rec);
    static DWORD WINAPI threadProc(LPVOID param);

    std::wstring name_;
    BYTE* propsBuf_ = nullptr;       // EVENT_TRACE_PROPERTIES（保持存活至停止）
    size_t propsBufSize_ = 0;
    TRACEHANDLE sessionHandle_ = 0;
    TRACEHANDLE traceHandle_ = 0;
    std::vector<ProviderEnable> providers_;
    Callback cb_;
    HANDLE thread_ = nullptr;        // 消费线程（CreateThread，便于有界等待）
    std::atomic<bool> running_{ false };
    std::atomic<bool> accepting_{ false };  // false 时回调直接丢弃，防止停止后继续落盘
    uint32_t stop_timeout_ms_ = 5000;
    uint32_t last_stop_ms_ = 0;
    uint64_t perf_freq_ = 10000000;  // 默认系统时间 100ns
    std::string warnings_;
    std::string last_error_;
};
