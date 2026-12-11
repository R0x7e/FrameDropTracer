// process_name_cache.h - 线程安全的 PID -> 进程名缓存
// 由进程指标采集器周期性刷新；事件/帧时间采集器读取以补全进程名。
#pragma once

#include <mutex>
#include <string>
#include <unordered_map>
#include <cstdint>

class ProcessNameCache {
public:
    void setAll(std::unordered_map<uint32_t, std::string>&& snapshot) {
        std::lock_guard<std::mutex> lk(mtx_);
        map_.swap(snapshot);
    }

    std::string get(uint32_t pid) const {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = map_.find(pid);
        return it == map_.end() ? std::string() : it->second;
    }

private:
    mutable std::mutex mtx_;
    std::unordered_map<uint32_t, std::string> map_;
};
