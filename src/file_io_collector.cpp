// file_io_collector.cpp - 文件级 IO 热点采集实现（TDH 解析内核文件事件）
//
// 关键点：不再依赖固定的旧版事件 ID（0/35/36）。Windows 10 19041 起
// Microsoft-Windows-Kernel-File 的 NameCreate/Read/Write 事件 ID 为 10/15/16，
// 且不同版本字段可能变化。这里按 provider 清单中的 Task/属性名自适应识别，
// 兼容新旧两套 ID，并把首次识别结果写入 etw_diagnostics.txt。
#include "file_io_collector.h"

#include <algorithm>
#include <cctype>
#include <cwctype>

#include "util.h"
#include "etw_session.h"

namespace {

// 内存上限：FileObject->文件名 与 (pid,文件) 聚合的条目上限，防止极端扫描撑爆内存
constexpr size_t kMaxObjNames = 200000;
constexpr size_t kMaxEntries  = 100000;

std::wstring wlower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool containsWord(const std::wstring& hay, const wchar_t* needle) {
    return wlower(hay).find(needle) != std::wstring::npos;
}

// 在属性名列表中按不区分大小写查找，返回清单中的原始拼写
// （TdhGetProperty 按精确名查找，必须用原始拼写，例如 IOSize 而非 IoSize）
std::wstring findProp(const std::vector<std::wstring>& props, const wchar_t* want) {
    for (const auto& p : props) {
        if (_wcsicmp(p.c_str(), want) == 0) return p;
    }
    return std::wstring();
}

} // namespace

bool FileIoCollector::init(const std::string& filePath, ProcessNameCache* nameCache,
                           uint32_t topN, std::string& err) {
    name_cache_ = nameCache;
    top_n_ = topN ? topN : 100;
    self_pid_ = GetCurrentProcessId();
    err.clear();

    volume_map_.clear();
    for (wchar_t d = L'A'; d <= L'Z'; ++d) {
        wchar_t drive[3] = { d, L':', 0 };
        wchar_t target[512] = { 0 };
        if (QueryDosDeviceW(drive, target, 511) > 0) {
            std::wstring t(target);
            // 存 "C:" 而非 "C:\"：拼接时路径remainder本身以 '\' 开头，
            // 旧实现会得到 "C:\\Users\..." 的双反斜杠。
            if (t.rfind(L"\\Device\\", 0) == 0)
                volume_map_[t] = std::wstring(drive);
        }
    }

    std::vector<std::string> header = {
        "elapsed_ms", "wallclock", "pid", "process_name", "file_path",
        "read_bytes", "write_bytes", "event_count"
    };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }
    return true;
}

FileIoCollector::Shape FileIoCollector::resolveShape(PEVENT_RECORD rec) {
    Shape sh;
    if (!rec) return sh;

    const uint16_t id = rec->EventHeader.EventDescriptor.Id;

    std::vector<BYTE> buf;
    PTRACE_EVENT_INFO info = nullptr;
    std::wstring task, opcode;
    bool hasName = false, hasObj = false;
    std::vector<std::wstring> props;

    if (tdhx::getInfo(rec, &buf, &info)) {
        for (ULONG i = 0; i < info->TopLevelPropertyCount; ++i)
            props.push_back(tdhx::propNameAt(info, buf, i));
        task = tdhx::taskName(info, buf);
        opcode = tdhx::opcodeName(info, buf);

        sh.nameProp = findProp(props, L"FileName");
        sh.sizeProp = findProp(props, L"IoSize");       // 本机清单为 IOSize
        if (sh.sizeProp.empty()) sh.sizeProp = findProp(props, L"TransferSize");
        if (sh.sizeProp.empty()) sh.sizeProp = findProp(props, L"ByteCount");

        // 文件对象标识：新版 NameCreate 只有 FileKey（无 FileObject），
        // 读写事件两者都有。统一优先用 FileKey，保证两侧键一致。
        sh.objProp = findProp(props, L"FileKey");
        if (sh.objProp.empty()) sh.objProp = findProp(props, L"FileObject");

        hasName = !sh.nameProp.empty();
        hasObj  = !sh.objProp.empty();

        if (hasName) sh.nameInTypeKnown = tdhx::propInType(info, buf, sh.nameProp.c_str(), &sh.nameInType);
    }

    // ---- 判定事件类型 ----
    if (hasName) {
        sh.kind = Kind::Name;
    } else if (hasObj && !sh.sizeProp.empty()) {
        // 有文件对象 + 尺寸字段 => 读写事件，读/写按 Task 名判定，失败再按 ID 兜底
        if (containsWord(task, L"read"))        sh.kind = Kind::Read;
        else if (containsWord(task, L"write"))  sh.kind = Kind::Write;
        else if (id == 15 || id == 35)          sh.kind = Kind::Read;
        else if (id == 16 || id == 36)          sh.kind = Kind::Write;
    }

    // ---- 元数据缺失/不完整时按已知 ID 兜底（旧版 0/35/36，新版 10/15/16）----
    if (sh.kind == Kind::Unknown) {
        if (id == 0 || id == 10)       sh.kind = Kind::Name;
        else if (id == 35 || id == 15) sh.kind = Kind::Read;
        else if (id == 36 || id == 16) sh.kind = Kind::Write;
    }

    // 属性名兜底（元数据不可用时按经验名尝试）
    if (sh.kind == Kind::Name) {
        if (sh.nameProp.empty()) sh.nameProp = L"FileName";
        if (sh.sizeProp.empty()) sh.sizeProp = L"IoSize";
    }
    if ((sh.kind == Kind::Read || sh.kind == Kind::Write) && sh.sizeProp.empty())
        sh.sizeProp = L"IoSize";
    if (sh.objProp.empty()) sh.objProp = L"FileObject";

    // ---- 诊断说明 ----
    sh.note = "kind=";
    sh.note += (sh.kind == Kind::Name ? "Name" : sh.kind == Kind::Read ? "Read" :
                sh.kind == Kind::Write ? "Write" : "Unknown");
    if (!sh.nameProp.empty()) sh.note += " nameProp=" + std::string(sh.nameProp.begin(), sh.nameProp.end());
    if (!sh.sizeProp.empty()) sh.note += " sizeProp=" + std::string(sh.sizeProp.begin(), sh.sizeProp.end());
    if (!sh.objProp.empty()) sh.note += " objProp=" + std::string(sh.objProp.begin(), sh.objProp.end());

    return sh;
}

const FileIoCollector::Shape& FileIoCollector::shapeFor(PEVENT_RECORD rec) {
    const EVENT_DESCRIPTOR& d = rec->EventHeader.EventDescriptor;
    const uint32_t key = (static_cast<uint32_t>(d.Id) << 16) | d.Version;

    auto it = shapes_.find(key);
    if (it != shapes_.end()) return it->second;

    Shape sh = resolveShape(rec);
    diag_.noteOnce(key, "[KernelFile] " + tdhx::describe(rec) + " -> " + sh.note);
    return shapes_.emplace(key, sh).first->second;
}

void FileIoCollector::onEvent(PEVENT_RECORD rec) {
    if (!rec) return;
    if (!IsEqualGUID(rec->EventHeader.ProviderId, GUID_KernelFile)) return;

    ++events_seen_;

    const uint32_t pid = rec->EventHeader.ProcessId;
    if (pid == self_pid_) return;  // 过滤工具自身写盘，避免自我反馈

    const Shape& sh = shapeFor(rec);
    if (sh.kind == Kind::Unknown) { ++unknown_events_; return; }

    if (sh.kind == Kind::Name) {
        uint64_t fileObject = 0;
        if (!tdhx::getU64(rec, sh.objProp.c_str(), &fileObject) || fileObject == 0) return;

        std::wstring fileName;
        if (sh.nameInTypeKnown) {
            tdhx::getStr(rec, sh.nameProp.c_str(), sh.nameInType, &fileName);
        } else {
            // 元数据获取失败：先按 null 结尾，再按 counted 兜底
            if (!tdhx::getStr(rec, sh.nameProp.c_str(), tdhx::InTypeUnicodeString, &fileName) ||
                fileName.empty()) {
                tdhx::getStr(rec, sh.nameProp.c_str(), tdhx::InTypeCountedString, &fileName);
            }
        }

        if (!fileName.empty()) {
            // FIFO 淘汰：旧实现达到上限时整表清空，实机 30 分钟采集里名称匹配率
            // 因此只有 8%（17751/218307）；改为按插入顺序淘汰最旧的条目。
            if (obj_to_name_.size() >= kMaxObjNames) {
                while (obj_to_name_.size() >= kMaxObjNames && !obj_order_.empty()) {
                    auto old = obj_to_name_.find(obj_order_.front());
                    obj_order_.pop_front();
                    if (old != obj_to_name_.end()) obj_to_name_.erase(old);
                }
            }
            obj_to_name_[fileObject] = fileName;
            obj_order_.push_back(fileObject);
            // 部分版本 NameCreate 用 FileKey、读写事件用 FileObject，两个键都登记以便互查
            if (sh.objProp != L"FileObject") {
                uint64_t alt = 0;
                if (tdhx::getU64(rec, L"FileObject", &alt) && alt && alt != fileObject) {
                    obj_to_name_[alt] = fileName;
                    obj_order_.push_back(alt);
                }
            }
            return;
        }
        return;
    }

    // ---- 读 / 写 ----
    ++io_events_;

    uint64_t fileObject = 0;
    if (!tdhx::getU64(rec, sh.objProp.c_str(), &fileObject) || fileObject == 0) return;

    uint64_t ioSize = 0;
    tdhx::getU64(rec, sh.sizeProp.c_str(), &ioSize);

    auto it = obj_to_name_.find(fileObject);
    if (it == obj_to_name_.end() && sh.objProp != L"FileObject") {
        // 名称侧可能只登记了 FileObject，回退再查一次
        uint64_t alt = 0;
        if (tdhx::getU64(rec, L"FileObject", &alt) && alt)
            it = obj_to_name_.find(alt);
    }
    if (it == obj_to_name_.end()) return;  // 尚未有 NameCreate 映射
    ++matched_io_;
    const std::wstring& file = it->second;

    const bool isRead = (sh.kind == Kind::Read);

    std::lock_guard<std::mutex> lk(aggs_mtx_);
    auto& inner = aggs_[pid];
    auto a = inner.find(file);
    if (a == inner.end()) {
        if (total_entries_ >= kMaxEntries) return;
        Agg agg;
        if (isRead) agg.read_bytes = ioSize; else agg.write_bytes = ioSize;
        agg.count = 1;
        inner.emplace(file, std::move(agg));
        ++total_entries_;
    } else {
        if (isRead) a->second.read_bytes += ioSize;
        else        a->second.write_bytes += ioSize;
        a->second.count++;
    }
}

void FileIoCollector::flushHotspots(uint64_t start100ns, uint64_t windowEnd100ns) {
    // 取出当前聚合并清空
    decltype(aggs_) snapshot;
    {
        std::lock_guard<std::mutex> lk(aggs_mtx_);
        snapshot.swap(aggs_);
        total_entries_ = 0;
    }

    const uint64_t winStart = window_start_ft_ ? window_start_ft_ : start100ns;
    window_start_ft_ = windowEnd100ns ? windowEnd100ns : util::nowFileTime100ns();

    std::string wall = util::formatWallclock(winStart);
    std::string el = std::to_string(util::elapsedMs(winStart, start100ns));

    struct Row { uint32_t pid; std::wstring file; Agg agg; };
    std::vector<Row> rows;
    for (auto& kv : snapshot) {
        for (auto& f : kv.second) {
            rows.push_back({ kv.first, f.first, f.second });
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return (a.agg.read_bytes + a.agg.write_bytes) > (b.agg.read_bytes + b.agg.write_bytes);
    });
    if (rows.size() > top_n_) rows.resize(top_n_);

    for (const auto& r : rows) {
        // NT 路径转 DOS 路径（无法映射则保留原样）
        std::wstring path = r.file;
        for (const auto& v : volume_map_) {
            if (path.rfind(v.first, 0) == 0) {
                path = v.second + path.substr(v.first.size());
                break;
            }
        }

        std::vector<std::string> cells;
        cells.push_back(el);
        cells.push_back(wall);
        cells.push_back(std::to_string(r.pid));
        // PID 0 = 系统上下文（无法归属到具体进程），显式标注而不是留空
        cells.push_back(r.pid == 0 ? std::string("System")
                                   : (name_cache_ ? name_cache_->get(r.pid) : std::string()));
        cells.push_back(util::w2u8(path));
        cells.push_back(std::to_string(r.agg.read_bytes));
        cells.push_back(std::to_string(r.agg.write_bytes));
        cells.push_back(std::to_string(r.agg.count));
        writer_.writeRow(cells);
    }
}

void FileIoCollector::shutdown() {
    writer_.close();
}
