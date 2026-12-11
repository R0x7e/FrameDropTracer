# FrameDropTracer

> 面向 Windows 的掉帧根因定位工具：把「卡了哪一帧」与「当时谁在抢 CPU / 扫盘 / 降频」对齐到同一条时间轴。

![Platform](https://img.shields.io/badge/Platform-Windows%2010%2B-0078D4?style=flat-square)
![Language](https://img.shields.io/badge/C%2B%2B-17-00599C?style=flat-square)
![Telemetry](https://img.shields.io/badge/Telemetry-ETW%20%2B%20PDH-6B42A6?style=flat-square)
![Analysis](https://img.shields.io/badge/Analysis-Python-3776AB?style=flat-square)

---

## 目录

- [快速开始](#快速开始)
- [功能概览](#功能概览)
- [构建](#构建)
- [使用](#使用)
- [输出文件](#输出文件)
- [自动分析](#自动分析)
- [判读规则](#判读规则)
- [限制与说明](#限制与说明)
- [目录结构](#目录结构)

---

## 快速开始

1. 以**管理员身份**打开终端（ETW 采集需要提升权限）。
2. 运行一次限时采集：

   ```bat
   .\bin\FrameDropTracer.exe --duration 60 --interval 500 --top 12
   ```

3. 感觉卡顿时按 `F8` 打点；结束按 `F12` 或 `Ctrl+C`。
4. 查看退出摘要，再生成详细报告：

   ```bat
   python analyze.py "bin\logs\<时间戳>"
   ```

### 常用命令示例

| 场景 | 命令 |
| :--- | :--- |
| 采集 60 秒（最小复现） | `.\bin\FrameDropTracer.exe --duration 60 --interval 500 --top 12` |
| 采集 60 分钟（长时间挂机复现） | `.\bin\FrameDropTracer.exe --duration 3600 --interval 500 --top 12` |
| 一直采集，直到按 `F12` / `Ctrl+C` 手动停止 | `.\bin\FrameDropTracer.exe --duration 0 --interval 500 --top 20` |
| 使用自定义配置文件 | `.\bin\FrameDropTracer.exe --config config.ini` |
| 降低开销：关闭文件 IO 热点，只保留帧时间与进程指标 | `.\bin\FrameDropTracer.exe --duration 600 --no-fileio --top 20` |
| 只关注指定进程 | `.\bin\FrameDropTracer.exe --duration 1800 --focus "game.exe;ace.exe"` |

> `--duration 0` 与不传 `--duration` 都表示持续运行；`--interval` 单位为毫秒，`--top` 为记录的进程数。
> 长时采集建议优先用 `F8` 打点标记问题时刻，避免事后在大量数据中盲找。

> 默认输出位于**可执行文件同级的 `logs/`**，即 `bin/logs/<时间戳>/`。该目录已加入 `.gitignore`，不会进入版本库。

---

## 功能概览

| 维度 | 输出文件 | 采集来源 |
| :--- | :--- | :--- |
| 静态系统信息 | `system_info.json` | WMI（OS / CPU / GPU / 磁盘 / 内存） |
| 系统级指标 | `system_metrics.csv` | PDH + 原生 API（CPU / 内存 / 磁盘 / 队列 / GPU / 网络） |
| 进程级指标 | `process_metrics.csv` | 原生 API（per-PID CPU / 内存 / 磁盘 IO） |
| 进程事件 | `events.csv` | ETW（Kernel-Process） |
| 帧时间 | `frametimes.csv` | ETW（DxgKrnl Present） |
| 文件级 IO 热点 | `file_io_hotspots.csv` | ETW（Kernel-File） |
| 散热 / 频率 / 显存 | `thermal.csv` | PDH + WMI + NVML |
| 窗口 / 焦点 / 显示模式 | `window_focus.csv` | 原生 API 轮询 |
| 手动打点 | `marks.csv` | 热键 |
| 配置快照 | `config_snapshot.json` | 本次运行参数 |
| 事件字段诊断 | `etw_diag_*.txt` | TDH 清单解析结果 |

---

## 构建

<details>
<summary><strong>Windows + Visual Studio 2022</strong></summary>

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
```

</details>

<details>
<summary><strong>Windows + MinGW-w64</strong></summary>

```bat
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

</details>

<details>
<summary><strong>Linux 交叉编译（仅验证用）</strong></summary>

```bash
cmake -S . -B build -DCMAKE_SYSTEM_NAME=Windows \
      -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
      -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

</details>

当前验证工具链为 **MinGW-w64（GCC 13.1）+ CMake/Ninja**，`-Wall -Wextra` 零告警。

---

## 使用

### 一键脚本（推荐）

双击 `start.bat`：

- 自动请求管理员权限并运行；
- 卡顿时按 `F8` 打点，结束按 `F12` 或 `Ctrl+C`；
- 退出时控制台直接输出初步摘要，无需 Python。

### 手动运行

1. 复制 `config.example.ini` 为 `config.ini` 并按需修改。
2. 以提升权限运行：

   ```bat
   FrameDropTracer.exe config.ini
   ```

3. 启动目标游戏或应用，正常复现问题。
4. 打点并正常退出，数据保存在 `bin/logs/<启动时间戳>/`。

### 命令行参数

命令行参数优先于配置文件；`--config` 可指定其他配置文件。

| 参数 | 说明 |
| :--- | :--- |
| `--config <path>` | 指定配置文件 |
| `--interval <ms>` | 采样间隔，默认 `500` |
| `--output <dir>` | 输出根目录，默认 `logs` |
| `--duration <sec>` | 运行时长，`0` 表示手动停止 |
| `--top <n>` | 记录的进程数，默认 `40`，上限 `500` |
| `--focus <names>` | 关注进程名，分号分隔 |
| `--no-frametime` | 关闭帧时间采集 |
| `--no-events` | 关闭进程事件采集 |
| `--no-fileio` | 关闭文件 IO 热点采集 |
| `--no-gpu` / `--no-network` | 关闭 GPU / 网络采集 |
| `--no-thermal` | 关闭散热 / 频率 / 显存采集 |
| `--no-window` | 关闭窗口 / 焦点采集 |
| `--help` | 显示帮助 |

---

## 输出文件

<details>
<summary><strong>system_metrics.csv — 系统级</strong></summary>

| 字段 | 含义 |
| :--- | :--- |
| `elapsed_ms` | 自启动经过的毫秒，统一时间轴 |
| `wallclock` | 绝对时间 `YYYY-MM-DD HH:MM:SS.mmm` |
| `cpu_total_pct` | CPU 总占用率 |
| `mem_avail_mb` / `mem_committed_mb` / `mem_commit_limit_mb` | 内存状态 |
| `cpu_dpc_pct` / `cpu_interrupt_pct` | DPC / 中断时间占比，驱动级抖动排查 |
| `ctx_switches_per_sec` | 上下文切换率 |
| `diskN_read_bps` / `diskN_write_bps` | 第 N 块盘读写字节 / 秒 |
| `diskN_queue_len` | 磁盘队列长度，判断 IO 瓶颈的关键 |
| `diskN_active_pct` | 磁盘活动时间百分比 |
| `diskN_avg_read_ms` / `diskN_avg_write_ms` | 磁盘平均读 / 写响应时间 |
| `gpu_3d_max_pct` / `net_total_bps` | GPU 占用 / 网络吞吐（可用时） |

</details>

<details>
<summary><strong>process_metrics.csv — 进程级 Top-N</strong></summary>

| 字段 | 含义 |
| :--- | :--- |
| `pid` / `name` / `path` | 进程标识 |
| `cpu_pct` | 单核基准 CPU 占用，多线程进程可 `>100` |
| `working_set_kb` / `private_kb` | 内存占用 |
| `io_read_bps` / `io_write_bps` | 进程磁盘读写速率，定位「谁在扫盘」的关键 |
| `page_faults_per_sec` | 页故障 / 秒，识别内存压力与硬缺页 |
| `threads` | 线程数 |
| `is_focus` | 是否命中关注进程名单 |

</details>

<details>
<summary><strong>frametimes.csv — 帧时间与 CPU/GPU 归因</strong></summary>

| 字段 | 含义 |
| :--- | :--- |
| `frame_ms` | 相邻两帧的**呈现**间隔，同一进程同一呈现流 |
| `submit_frame_ms` | 相邻两帧的**提交**间隔，反映 CPU 侧节奏 |
| `submit_to_present_ms` | 提交到呈现的延迟，反映 GPU / 呈现管线 |
| `stutter` | 是否卡顿（`1` / `0`） |

关键规则：

- **空闲重置**：间隔超过 `max(frame_idle_reset_ms, 该流基线中位数 × 4)` 视为应用空闲，不输出该帧，避免几百秒的伪帧时间。
- **卡顿判定**：`frame_ms > max(frame_stutter_ms, 该流近期中位数 × frame_stutter_ratio)`，且流需具备渲染资格（≥20 帧、基线中位数 ≤250ms）。
- **Token 配对**：`submit_to_present_ms` 优先按 PresentHistory `Token` 全局配对，无 Token 时回退到流内 FIFO。
- **系统上下文过滤**：`pid = 0/4` 的事件不落盘，避免多个应用的呈现事件混在一起。
- 若完全没有 `submit_frame_ms`，摘要会提示「CPU/GPU 归因不可用」；`etw_diag_frametime.txt` 记录各事件 ID 的到达数，用于区分「事件未出现」与「配对失败」。

</details>

<details>
<summary><strong>events.csv — 进程事件</strong></summary>

| 字段 | 含义 |
| :--- | :--- |
| `event_type` | `start` / `end` |
| `pid` / `name` | 进程 ID 与名称，极短命进程名称可能为空 |

</details>

<details>
<summary><strong>file_io_hotspots.csv — 文件级 IO 热点</strong></summary>

每 `file_io_hotspot_interval_ms`（默认 5s）输出一次，按 `read_bytes + write_bytes` 降序取 Top-N。

| 字段 | 含义 |
| :--- | :--- |
| `elapsed_ms` / `wallclock` | 窗口**起始**时刻，便于与采样数据对齐 |
| `pid` / `process_name` | 发起 IO 的进程；`pid=0` 记为 `System` |
| `file_path` | 文件路径，尽力由 NT 设备路径转为 DOS 盘符路径 |
| `read_bytes` / `write_bytes` / `event_count` | 窗口内累计读写字节数与操作次数 |

- 文件名仅覆盖**采集开始后**打开的文件句柄，采集前已加载的资源不会映射；实测关联率约 8%，因此该表是「能看到的祸首」而非全量账本。
- 采集端不写死事件 ID，而是读取 provider 清单中的 Task 名和属性名自适应识别，兼容新旧 ID 与字段名；首次识别结果写入 `etw_diag_fileio.txt`。

</details>

<details>
<summary><strong>thermal.csv — 散热 / 频率 / 显存</strong></summary>

| 字段 | 含义 |
| :--- | :--- |
| `cpu_perf_pct` | CPU 当前频率相对标称基频的百分比，睿频时可 `>100` |
| `cpu_temp_c` | CPU 温度，WMI ACPI 热区，桌面机可能为空 |
| `gpu_vram_dedicated_mb` / `gpu_vram_shared_mb` / `gpu_vram_committed_mb` | GPU 显存占用 |
| `gpu_temp_c` | GPU 温度，NVML，仅 NVIDIA |
| `gpu_clock_mhz` | GPU 图形时钟，NVML，仅 NVIDIA |

判读应与**自身基线**对比；明显低于基线才说明降频或撞功耗墙，而非简单以 `100%` 为界。

</details>

<details>
<summary><strong>window_focus.csv — 窗口 / 焦点 / 显示模式</strong></summary>

| 字段 | 含义 |
| :--- | :--- |
| `fg_pid` / `fg_process` / `fg_title` | 前台窗口标识 |
| `fullscreen` | 前台窗口是否覆盖整个屏幕 |
| `dwm_composed` | DWM 是否开启合成 |
| `screen_width` / `screen_height` / `refresh_rate` | 分辨率与刷新率，变化时记录 |

</details>

---

## 自动分析

```bat
python analyze.py "bin\logs\<时间戳>" --top 10
```

脚本自动完成：识别卡顿窗口 → 对齐进程 / 文件 IO / 散热数据 → 输出 **CPU / GPU / IO / 散热 四选一**根因结论，并保存为 `analysis_report.txt`。

数据质量规则：

- 卡顿按**进程自身基线**判定，只统计连续呈现流（≥20 帧且中位数 ≤250ms）。
- 报告区分「连续呈现流」与「全部帧」，避免低频刷新把均值抬到几百毫秒。
- 每个窗口只取主导呈现进程做归因，基线也只用该进程的数据。
- 离群帧过密、合并窗口覆盖超过 `--max-window-coverage`（默认 50%）时，改为分析最严重窗口的 ±1s 邻域并告警。
- 基线无效或正常期 IO 过小时显示 `N/A`，避免失真倍率。
- 报告包含数据质量提示，例如缺少提交 / 呈现分离数据时标为「复合 / 待定」。

可调阈值：`--cpu-perf-drop`、`--cpu-temp`、`--submit-ratio`、`--present-ratio`、`--disk-queue-thresh`、`--stutter-ratio`、`--idle-reset`、`--window-margin`、`--max-window-coverage`。

手动分析时：在 `frametimes.csv` 找到 `stutter=1` 的时间段，用 `marks.csv` 辅助定位，再到 `process_metrics.csv` / `file_io_hotspots.csv` / `system_metrics.csv` 中按同一窗口筛选证据。

---

## 判读规则

```mermaid
flowchart LR
    A["采集窗口内的离群帧"] --> B{"有提交/呈现分离数据?"}
    B -- 否 --> U["复合 / 待定"]
    B -- 是 --> C{"submit_frame_ms 变大?"}
    C -- 是 --> D{"磁盘队列高?"}
    D -- 是 --> I["IO 争用"]
    D -- 否 --> P["CPU 争用"]
    C -- 否 --> E{"submit_to_present_ms 变大?"}
    E -- 是 --> G["GPU 渲染慢 / 着色器编译"]
    E -- 否 --> T{"cpu_perf_pct 低于基线?"}
    T -- 是 --> H["散热降频 / 功耗墙"]
    T -- 否 --> U
```

判读口径：

- **CPU 争用**：提交间隔变大，但无高磁盘负载。
- **IO 争用**：提交被延迟 + 磁盘队列高 + 某进程高 IO，常见于反外挂扫盘。
- **GPU 渲染慢**：提交稳定，提交到呈现延迟变大。
- **散热降频**：`cpu_perf_pct` 明显低于基线，或温度越界。
- **数据不足**：缺少 `PresentHistory_Start(171)` 时，只能得到呈现帧间隔，CPU / GPU 无法分离。

---

## 限制与说明

### 权限与事件源

- **管理员权限**：ETW（进程事件、帧时间、文件 IO）需要提升权限。程序不再凭「是否属于管理员组」推断，而是以 ETW 会话实际启动结果为准；只有启动失败时才按令牌提升状态给出可操作提示。
- **帧时间覆盖**：基于 DxgKrnl `PresentHistory_Start(171)` / `PresentHistory_Info(172)` / `Present_Info(184)`。部分 Windows 10 构建上 `171` 不出现，导致 `submit_frame_ms` 与 `submit_to_present_ms` 为空；此时摘要会明确提示归因不可用。
- **Present_Info 无 PID**：`Present_Info(184)` 的清单不含 `ProcessId`，PID 为 `0/4` 的事件无法归属，会丢弃并计入「无法归属」。
- **多交换链**：事件不含交换链标识，只能按 `(进程, hAdapter)` 分流；同一进程多条交换链仍可能混入同一条流，1ms 内重复事件会去重。

### 判读口径

- **进程 CPU%**：单核基准，多线程可 `>100`，与任务管理器归一化口径不同。
- **同名进程**：用 PID 区分；极短命进程在 `events.csv` 中名称可能为空。
- **文件 IO 开销**：启用后会捕获所有进程的读写事件，事件量大；不需要时用 `--no-fileio` 关闭。
- **突发采样**：依赖 `Current Disk Queue Length` 超阈值；NVMe 或带写缓存高速盘可能长期不触发，应直接结合 `diskN_active_pct` 与进程 IO 排行判读。

### 运行行为

- **文件名覆盖**：`NameCreate` 只覆盖采集开始后打开的文件；建议先启动采集再启动目标游戏。
- **退出耗时**：数据截止点固定在采样循环结束时刻，关闭各采集器采用有界等待（ETW 5s / 热键 3s）。若控制台处于 QuickEdit 选择态，摘要打印可能被阻塞；**摘要中的「采集时长」可能包含退出阶段的等待，实际有效采集以 CSV 最后时间戳为准**。
- **时钟校验**：会话按系统时间时钟（100ns）采集，帧时间按实际 `PerfFreq` 换算。
- **自身开销**：`FrameDropTracer.exe` 也会出现在记录中，分析时可排除。
- **NVML 依赖**：GPU 温度 / 时钟依赖 NVIDIA 驱动的 `nvml.dll`；AMD / Intel 显卡这两项为空，但 CPU 频率百分比与显存占用仍可用。

### 验证状态

- 合成事件探针覆盖 Kernel-File 字段解析、路径转换、窗口标签、DxgKrnl Token 配对、渲染流资格、逐流空闲阈值与 PID 过滤。
- `elevation_probe` 覆盖三态权限判定与「ETW 成功 / 失败 × 三态权限」的全部提示分支。
- `analyze.py` 的归因、退化防护、`N/A` 处理已用合成数据与历史数据验证。
- 提权运行已确认 ETW 会话成功启动，管理员误报消除；`etw_diag_*.txt` 记录实际事件字段。

---

## 目录结构

```text
FrameDropTracer/
├── .gitignore                 忽略本地采集日志与探针临时输出
├── CMakeLists.txt
├── config.example.ini
├── README.md
├── start.bat                  一键启动，自动提权
├── analyze.py                 自动分析，输出四选一结论
├── bin/
│   ├── FrameDropTracer.exe    已编译的 64 位可执行文件
│   └── logs/                  采集输出，本地保留，不入版本库
├── build/                     CMake/Ninja 构建目录
├── src/
│   ├── main.cpp               主控 / 采样循环 / 退出摘要
│   ├── elevation_util.h/.cpp  令牌提升状态三态判定
│   ├── etw_session.h/.cpp     ETW 会话与错误诊断
│   ├── frame_time.h/.cpp      帧时间与 CPU/GPU 归因
│   ├── file_io_collector.h/.cpp 文件级 IO 热点
│   ├── thermal_metrics.h/.cpp 散热 / 频率 / 显存
│   ├── window_focus.h/.cpp    窗口 / 焦点 / 显示模式
│   ├── system_metrics.h/.cpp  系统级指标
│   ├── process_metrics.h/.cpp 进程级指标
│   ├── pdh_util.h             PDH 封装
│   ├── config.h               INI 配置
│   ├── writer.h/.cpp          CSV 写入器（UTF-8 BOM）
│   └── marker.h/.cpp          热键
└── tests/
    ├── elevation_probe.cpp    权限提示分支探针
    ├── file_io_probe.cpp      文件 IO 解析探针
    └── frame_time_probe.cpp   帧时间解析探针
```
