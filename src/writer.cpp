#include "writer.h"
#include "util.h"

CsvWriter::~CsvWriter() { close(); }

bool CsvWriter::open(const std::string& path, const std::vector<std::string>& header) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (file_.is_open()) file_.close();
    file_.open(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!file_.is_open()) return false;
    // UTF-8 BOM，便于 Excel 直接打开
    const char bom[3] = { static_cast<char>(0xEF), static_cast<char>(0xBB), static_cast<char>(0xBF) };
    file_.write(bom, 3);
    file_ << util::joinRow(header) << "\n";
    rows_ = 0;
    return true;
}

void CsvWriter::writeRow(const std::vector<std::string>& cells) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_.is_open()) return;
    file_ << util::joinRow(cells) << "\n";
    ++rows_;
}

void CsvWriter::flush() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (file_.is_open()) file_.flush();
}

void CsvWriter::close() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
}
