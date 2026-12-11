// writer.h - 线程安全的 CSV 写入器（UTF-8 带 BOM）
#pragma once

#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include <cstdint>

class CsvWriter {
public:
    CsvWriter() = default;
    ~CsvWriter();

    CsvWriter(const CsvWriter&) = delete;
    CsvWriter& operator=(const CsvWriter&) = delete;

    // 打开文件并写入 BOM + 表头。
    bool open(const std::string& path, const std::vector<std::string>& header);

    void writeRow(const std::vector<std::string>& cells);
    void flush();
    void close();

    bool isOpen() const { return file_.is_open(); }
    uint64_t rowCount() const { return rows_; }

private:
    std::ofstream file_;
    std::mutex    mtx_;
    uint64_t      rows_ = 0;
};
