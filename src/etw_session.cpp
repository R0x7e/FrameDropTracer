// etw_session.cpp - ETW 会话实现
#include "etw_session.h"

#include <cstring>
#include <cstdlib>

#include "util.h"

EtwSession* EtwSession::s_instance_ = nullptr;

void WINAPI EtwSession::recordCallback(PEVENT_RECORD rec) {
    auto* self = s_instance_;
    if (self && self->accepting_.load() && self->cb_) self->cb_(rec);
}

// 消费线程主体：ProcessTrace 用局部句柄副本，避免停止阶段主线程改写成员造成竞态
DWORD WINAPI EtwSession::threadProc(LPVOID param) {
    auto* self = static_cast<EtwSession*>(param);
    TRACEHANDLE local = self->traceHandle_;
    ProcessTrace(&local, 1, nullptr, nullptr);
    return 0;
}

bool EtwSession::start(const std::wstring& sessionName,
                       const std::vector<ProviderEnable>& providers,
                       std::string& err) {
    err.clear();
    warnings_.clear();
    last_error_.clear();
    if (running_.load()) return true;

    name_ = sessionName;
    providers_ = providers;

    // 分配 EVENT_TRACE_PROPERTIES 缓冲区（含 LoggerName 字符串）。
    size_t nameBytes = (sessionName.size() + 1) * sizeof(wchar_t);
    propsBufSize_ = sizeof(EVENT_TRACE_PROPERTIES) + nameBytes + 64;
    propsBuf_ = static_cast<BYTE*>(std::calloc(1, propsBufSize_));
    if (!propsBuf_) {
        last_error_ = "EVENT_TRACE_PROPERTIES 内存分配失败";
        err = last_error_;
        return false;
    }

    auto* props = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(propsBuf_);
    props->Wnode.BufferSize = static_cast<ULONG>(propsBufSize_);
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->Wnode.ClientContext = 0;           // 系统时间（FILETIME，100ns）
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    std::memcpy(propsBuf_ + props->LoggerNameOffset, sessionName.c_str(), nameBytes);

    // 显式配置缓冲区，避免高事件率（帧时间/文件IO）下丢事件
    props->BufferSize = 256;      // 每个缓冲区 256 KB
    props->MinimumBuffers = 32;   // 最少缓冲区数
    props->MaximumBuffers = 128;  // 最多缓冲区数
    props->FlushTimer = 1;        // 1 秒刷新（降低实时消费延迟）

    ULONG status = StartTraceW(&sessionHandle_, name_.c_str(), props);
    if (status != ERROR_SUCCESS) {
        last_error_ = "StartTrace 失败 (error " + std::to_string(status) + ")";
        err = last_error_;
        std::free(propsBuf_);
        propsBuf_ = nullptr;
        return false;
    }

    // 启用 providers
    for (const auto& p : providers_) {
        ULONG s = EnableTraceEx2(sessionHandle_, &p.guid, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                 p.level, p.any_keyword, p.all_keyword, 0, nullptr);
        if (s != ERROR_SUCCESS) {
            warnings_ += "EnableTraceEx2 失败 (error " + std::to_string(s) + "); ";
        }
    }

    // 打开消费
    EVENT_TRACE_LOGFILEW lf;
    std::memset(&lf, 0, sizeof(lf));
    lf.LoggerName = const_cast<LPWSTR>(name_.c_str());
    lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    lf.EventRecordCallback = &EtwSession::recordCallback;

    traceHandle_ = OpenTraceW(&lf);
    if (traceHandle_ == INVALID_PROCESSTRACE_HANDLE) {
        DWORD e = GetLastError();
        last_error_ = "OpenTrace 失败 (Win32 error " + std::to_string(e) + ")";
        err = last_error_;
        ControlTraceW(sessionHandle_, name_.c_str(), props, EVENT_TRACE_CONTROL_STOP);
        std::free(propsBuf_);
        propsBuf_ = nullptr;
        sessionHandle_ = 0;
        return false;
    }

    // 读取会话时钟频率，用于时间戳换算校验。
    // ClientContext=0（系统时间）时 PerfFreq 应为 10,000,000（100ns）。
    if (lf.LogfileHeader.PerfFreq.QuadPart > 0) {
        perf_freq_ = static_cast<uint64_t>(lf.LogfileHeader.PerfFreq.QuadPart);
    }
    if (perf_freq_ != 10000000ULL) {
        warnings_ += "ETW 时钟频率为 " + std::to_string(perf_freq_) +
                     "（非 100ns 系统时间），事件时间戳按该频率换算; ";
    }

    s_instance_ = this;
    accepting_.store(true);
    running_.store(true);
    thread_ = CreateThread(nullptr, 0, &EtwSession::threadProc, this, 0, nullptr);
    if (!thread_) {
        DWORD e = GetLastError();
        accepting_.store(false);
        running_.store(false);
        last_error_ = "消费线程创建失败 (Win32 error " + std::to_string(e) + ")";
        err = last_error_;
        ControlTraceW(sessionHandle_, name_.c_str(), props, EVENT_TRACE_CONTROL_STOP);
        sessionHandle_ = 0;
        std::free(propsBuf_);
        propsBuf_ = nullptr;
        s_instance_ = nullptr;
        return false;
    }

    return true;
}

void EtwSession::stop() {
    if (!running_.load() && !thread_ && !traceHandle_) return;

    const uint64_t t0 = GetTickCount64();
    // 先切断回调：即使消费线程迟迟不退出，也不会继续写入 CSV
    accepting_.store(false);
    running_.store(false);

    // 1) 先停会话：这是让实时会话的 ProcessTrace 返回的正规做法；
    //    仅 CloseTrace 在这一环境下不足以保证返回。
    if (sessionHandle_ && propsBuf_) {
        auto* props = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(propsBuf_);
        ControlTraceW(sessionHandle_, name_.c_str(), props, EVENT_TRACE_CONTROL_STOP);
        sessionHandle_ = 0;
    }

    // 2) 关闭消费句柄
    if (traceHandle_) {
        CloseTrace(traceHandle_);
        traceHandle_ = 0;
    }

    // 3) 有界等待消费线程退出
    bool exited = true;
    if (thread_) {
        DWORD w = WaitForSingleObject(thread_, stop_timeout_ms_);
        if (w == WAIT_OBJECT_0) {
            CloseHandle(thread_);
            thread_ = nullptr;
        } else {
            exited = false;
            warnings_ += "ETW 消费线程在 " + std::to_string(stop_timeout_ms_) +
                         "ms 内未退出（ProcessTrace 未返回），已跳过资源释放以避免挂起; ";
        }
    }

    if (exited) {
        // 会话已经 ControlTrace(STOP)，provider 随会话一同停止，无需再逐个禁用
        if (propsBuf_) {
            std::free(propsBuf_);
            propsBuf_ = nullptr;
        }
    }
    // 超时情况下故意泄漏 propsBuf_ 与线程句柄：此时进程即将退出，
    // 释放缓冲区反而会让仍在运行的 ProcessTrace 访问已释放内存。
    s_instance_ = nullptr;
    last_stop_ms_ = static_cast<uint32_t>(GetTickCount64() - t0);
}
