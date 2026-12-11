// ft_probe.cpp - 用合成 DxgKrnl 事件验证帧时间配对 / 空闲重置 / PID 过滤
//
// Build: g++ -std=c++17 -Isrc tests/frame_time_probe.cpp src/frame_time.cpp src/writer.cpp \
//            -o probe.exe -ltdh -ladvapi32
//
// 依据 provider 清单构造 171(PresentHistory_Start) 与 172(PresentHistory_Info)：
//   hAdapter(ptr) Token(ptr) Model(u32) TokenSize(u32) TokenData(u64)
// 预期：
//   1) 首个 Info 只建立基线，不输出；
//   2) 相同 Token 的 Start→Info 给出提交到呈现延迟；
//   3) 呈现间隔 > 1000ms 视为空闲，不输出该帧且 idle_resets+1；
//   4) pid=0 事件计入 unattributed，不落盘。
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <evntcons.h>

#include "etw_session.h"
#include "frame_time.h"

namespace {

struct Buf {
    std::vector<BYTE> data;
    void u64(uint64_t v) { BYTE b[8]; memcpy(b, &v, 8); data.insert(data.end(), b, b + 8); }
    void u32(uint32_t v) { BYTE b[4]; memcpy(b, &v, 4); data.insert(data.end(), b, b + 4); }
};

EVENT_RECORD makeRec(uint16_t id, uint32_t pid, uint64_t ft, Buf& b) {
    EVENT_RECORD rec{};
    rec.EventHeader.ProviderId = GUID_DxgKrnl;
    rec.EventHeader.EventDescriptor.Id = id;
    rec.EventHeader.ProcessId = pid;
    rec.EventHeader.TimeStamp.QuadPart = ft;
    rec.UserData = b.data.data();
    rec.UserDataLength = static_cast<ULONG>(b.data.size());
    return rec;
}

const uint64_t FREQ = 10000000ULL;  // 100ns

uint64_t msToTicks(double ms) { return static_cast<uint64_t>(ms * FREQ / 1000.0); }

void submit(FrameTimeCollector& c, uint32_t pid, uint64_t ft, uint64_t token, uint64_t adapter = 0xAA00) {
    Buf b;
    b.u64(adapter);   // hAdapter
    b.u64(token);     // Token
    b.u32(0);         // Model
    b.u32(0);         // TokenSize
    b.u64(0);         // TokenData
    EVENT_RECORD r = makeRec(171, pid, ft, b);
    c.onEvent(&r);
}

void present(FrameTimeCollector& c, uint32_t pid, uint64_t ft, uint64_t token, uint64_t adapter = 0xAA00) {
    Buf b;
    b.u64(adapter);   // hAdapter
    b.u64(token);     // Token
    b.u32(0);         // Model
    b.u32(0);         // TokenSize
    b.u64(0);         // TokenData
    EVENT_RECORD r = makeRec(172, pid, ft, b);
    c.onEvent(&r);
}

} // namespace

int main() {
    const char* csv = "ft_probe.csv";
    ProcessNameCache cache;
    FrameTimeCollector col;
    std::string err;
    if (!col.init(csv, &cache, err)) { printf("init failed\n"); return 1; }
    col.setStart(0);
    col.setPerfFreq(FREQ);
    col.setOptions(1000.0, 20, 3.0);

    const uint32_t pid = 100;

    // 帧1：Start A -> Info A（首帧，无输出）
    submit(col, pid, msToTicks(0), 0xA);
    present(col, pid, msToTicks(6.9), 0xA);

    // 帧2：Start B -> Info B（应输出 frame 8.9ms，延迟 2.0ms）
    submit(col, pid, msToTicks(13.8), 0xB);
    present(col, pid, msToTicks(15.8), 0xB);

    // 帧3：提交被延迟（Start 在 22.7，Info 在 82.7 => 提交间隔 68.9ms，延迟 60ms）
    submit(col, pid, msToTicks(22.7), 0xC);
    present(col, pid, msToTicks(82.7), 0xC);

    // 帧4：正常一帧
    submit(col, pid, msToTicks(89.6), 0xD);
    present(col, pid, msToTicks(91.6), 0xD);

    // 空闲 1500ms 后的一帧（应触发 idle reset，不输出）
    submit(col, pid, msToTicks(2350.0), 0xE);
    present(col, pid, msToTicks(2400.0), 0xE);

    // 空闲后恢复正常节奏（应重新开始输出）
    submit(col, pid, msToTicks(2406.9), 0xF);
    present(col, pid, msToTicks(2408.9), 0xF);
    submit(col, pid, msToTicks(2415.8), 0x10);
    present(col, pid, msToTicks(2417.8), 0x10);

    // pid=0 的系统上下文事件（应被丢弃）
    submit(col, 0, msToTicks(2424.0), 0x11);
    present(col, 0, msToTicks(2430.0), 0x11);

    // ---- 资格判据验证 1：连续呈现流（8.9ms）先铺够 24 帧，再给一个 66.9ms 离群帧 ----
    // 期望：离群帧被判 stutter=1（阈值 max(20, 基线×3)）
    uint64_t t = 2440.0;
    uint64_t tok = 0x100;
    for (int i = 0; i < 24; ++i) {
        submit(col, pid, msToTicks(t), tok);
        present(col, pid, msToTicks(t + 2.0), tok);
        t += 8.9; ++tok;
    }
    submit(col, pid, msToTicks(t), tok);
    present(col, pid, msToTicks(t + 66.9), tok);

    // ---- 资格判据验证 2：稀疏呈现流（pid=200，500ms 一次，30 帧）----
    // 期望：不产生任何卡顿（基线 500ms > 250ms，不具备资格），帧计入 nonRender
    uint64_t ts = 2440.0;
    uint64_t tok2 = 0x200;
    for (int i = 0; i < 30; ++i) {
        submit(col, 200, msToTicks(ts), tok2);
        present(col, 200, msToTicks(ts + 20.0), tok2);
        ts += 500.0; ++tok2;
    }

    col.shutdown();

    printf("frames=%llu stutter=%llu idleResets=%llu unattributed=%llu dedup=%llu "
           "maxMs=%.1f nonRender=%llu submitRows=%llu tokenHit=%llu tokenMiss=%llu\n",
           (unsigned long long)col.frameCount(), (unsigned long long)col.stutterCount(),
           (unsigned long long)col.idleResets(), (unsigned long long)col.unattributed(),
           (unsigned long long)col.dedupSkipped(), col.maxFrameMs(),
           (unsigned long long)col.nonRenderFrames(),
           (unsigned long long)col.submitRows(),
           (unsigned long long)col.tokenHits(), (unsigned long long)col.tokenMisses());

    FILE* f = fopen(csv, "rb");
    if (!f) { printf("no csv\n"); return 2; }
    char line[512];
    while (fgets(line, sizeof(line), f)) printf("%s", line);
    fclose(f);
    return 0;
}
