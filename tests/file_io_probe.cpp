// file_io_probe.cpp - 用合成 EVENT_RECORD 验证 Kernel-File 事件解析（无需管理员权限）
//
// Build: g++ -std=c++17 -Isrc tests/file_io_probe.cpp src/file_io_collector.cpp src/writer.cpp \
//            -o probe.exe -ltdh -ladvapi32
//
// 依据 provider 清单构造与实际布局一致的事件数据：
//   id=10 NameCreate: FileKey(ptr) + FileName(unicode string)
//   id=15 Read / 16 Write: ByteOffset(u64) Irp(ptr) ThreadId/IssuingThreadId FileObject(ptr) FileKey(ptr) IOSize(u32) IOFlags(u32)
// TDH 会按清单模板解码，因此能验证字段名与类型是否被正确识别。
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <evntcons.h>

#include "etw_session.h"
#include "file_io_collector.h"

namespace {

struct Buf {
    std::vector<BYTE> data;
    void u64(uint64_t v) { BYTE b[8]; memcpy(b, &v, 8); data.insert(data.end(), b, b + 8); }
    void u32(uint32_t v) { BYTE b[4]; memcpy(b, &v, 4); data.insert(data.end(), b, b + 4); }
    void wstr(const wchar_t* s) {
        const BYTE* p = reinterpret_cast<const BYTE*>(s);
        size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
        data.insert(data.end(), p, p + n);
    }
};

EVENT_RECORD makeRec(uint16_t id, uint16_t ver, Buf& buf, uint32_t pid, uint64_t ft) {
    EVENT_RECORD rec{};
    rec.EventHeader.ProviderId = GUID_KernelFile;
    rec.EventHeader.EventDescriptor.Id = id;
    rec.EventHeader.EventDescriptor.Version = ver;
    rec.EventHeader.ProcessId = pid;
    rec.EventHeader.TimeStamp.QuadPart = ft;
    rec.UserData = buf.data.data();
    rec.UserDataLength = static_cast<ULONG>(buf.data.size());
    return rec;
}

} // namespace

// 取本机第一个有盘符的 NT 设备名，用于验证 NT 路径 -> DOS 路径转换
static std::wstring pickDevice() {
    for (wchar_t d = L'C'; d <= L'Z'; ++d) {
        wchar_t drive[3] = { d, L':', 0 };
        wchar_t target[512] = { 0 };
        if (QueryDosDeviceW(drive, target, 511) > 0 && wcsncmp(target, L"\\Device\\", 7) == 0)
            return std::wstring(target);
    }
    return std::wstring(L"\\Device\\HarddiskVolume3");
}

int main() {
    const char* csv = "probe_out.csv";
    ProcessNameCache cache;
    FileIoCollector col;
    std::string err;
    if (!col.init(csv, &cache, 10, err)) {
        printf("init failed: %s\n", err.c_str());
        return 1;
    }

    uint64_t t0 = 132000000000000000ULL;
    uint64_t ft = t0;

    // 1) NameCreate：FileKey + FileName
    {
        Buf b;
        b.u64(0x0000000012345678ULL);                 // FileKey
        std::wstring ntPath = pickDevice() + L"\\Games\\demo\\pak01.pak";
        b.wstr(ntPath.c_str());                      // FileName
        EVENT_RECORD r = makeRec(10, 0, b, 4242, ft += 1000000);
        col.onEvent(&r);
    }
    // 2) Read：FileObject/FileKey 相同 + IOSize=4096
    {
        Buf b;
        b.u64(0x1000);      // ByteOffset
        b.u64(0x7FF000001111ULL); // Irp
        b.u64(0x2222);      // ThreadId
        b.u64(0x0000000012345678ULL); // FileObject
        b.u64(0x0000000012345678ULL); // FileKey
        b.u32(4096);        // IOSize
        b.u32(0);           // IOFlags
        EVENT_RECORD r = makeRec(15, 0, b, 4242, ft += 1000000);
        col.onEvent(&r);
    }
    // 3) Write：IOSize=8192（v1 布局，含 IssuingThreadId + ExtraFlags）
    {
        Buf b;
        b.u64(0x2000);
        b.u64(0x7FF000002222ULL);
        b.u64(0x0000000012345678ULL); // FileObject
        b.u64(0x0000000012345678ULL); // FileKey
        b.u32(0x3333);      // IssuingThreadId
        b.u32(8192);        // IOSize
        b.u32(0);           // IOFlags
        b.u32(0);           // ExtraFlags
        EVENT_RECORD r = makeRec(16, 1, b, 4242, ft += 1000000);
        col.onEvent(&r);
    }
    // 4) 未登记文件对象的读事件（应被丢弃，不崩溃）
    {
        Buf b;
        b.u64(0x1000); b.u64(0x1); b.u64(0x2); b.u64(0xDEADBEEF); b.u64(0xDEADBEEF); b.u32(512); b.u32(0);
        EVENT_RECORD r = makeRec(15, 0, b, 4242, ft += 1000000);
        col.onEvent(&r);
    }

    // 窗口 1：0 ~ 5s
    col.flushHotspots(t0, t0 + 50000000ULL);

    // 窗口 2：再产生一次读写，验证窗口标签按「窗口起始」而非冲刷时刻写入
    {
        Buf b;
        b.u64(0x1000); b.u64(0x9); b.u64(0xA); b.u64(0x0000000012345678ULL);
        b.u64(0x0000000012345678ULL); b.u32(65536); b.u32(0);
        EVENT_RECORD r = makeRec(15, 0, b, 4242, t0 + 70000000ULL);
        col.onEvent(&r);
    }
    col.flushHotspots(t0, t0 + 100000000ULL);
    col.shutdown();

    printf("events=%llu io=%llu matched=%llu unknown=%llu\n",
           (unsigned long long)col.eventsSeen(), (unsigned long long)col.ioEvents(),
           (unsigned long long)col.matchedIo(), (unsigned long long)col.unknownEvents());

    FILE* f = fopen(csv, "rb");
    if (!f) { printf("no csv\n"); return 2; }
    char line[512];
    while (fgets(line, sizeof(line), f)) printf("%s", line);
    fclose(f);
    return 0;
}
