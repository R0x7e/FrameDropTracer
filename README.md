# FrameDropTracer —— 网吧掉帧排查记录工具

Windows 后台数据记录工具，用于定位"游戏第一局掉帧、疑似反外挂/后台扫描抢资源"这类问题。
在游戏运行期间持续采集**系统级 + 进程级 + 磁盘IO + 帧时间 + 进程事件**数据并落盘为 CSV/JSON，
事后可把"掉帧时刻"与"进程 CPU/磁盘 IO 行为"精确对齐，锁定元凶进程。

## 功能概览

| 数据 | 文件 | 采集方式 |
|---|---|---|
| 静态系统信息 | `system_info.json` | WMI（OS/CPU/GPU/磁盘/内存） |
| 系统级指标 | `system_metrics.csv` | PDH + 原生 API（CPU/内存/每盘读写/队列长度/GPU/网络） |
| 进程级指标 | `process_metrics.csv` | 原生 API（per-PID CPU/内存/磁盘IO） |
| 进程创建/退出事件 | `events.csv` | ETW（Kernel-Process） |
| 帧时间 | `frametimes.csv` | ETW（DxgKrnl Present） |
| 文件级 IO 热点 | `file_io_hotspots.csv` | ETW（Kernel-File） |
| 散热/频率/显存 | `thermal.csv` | PDH + WMI + NVML（识别散热降频/功耗墙） |
| 窗口/焦点/显示模式 | `window_focus.csv` | 原生 API 轮询（前台窗口/全屏/DWM/分辨率刷新率） |
| 手动打点 | `marks.csv` | 热键 |
| 配置快照 | `config_snapshot.json` | 本次运行参数 |

## 构建

### Windows + Visual Studio 2022
```bat
cmake -S . -B build -A x64
cmake --build build --config Release
```

### Windows + MinGW-w64
```bat
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### Linux 交叉编译（验证用）
```bash
cmake -S . -B build -DCMAKE_SYSTEM_NAME=Windows \
      -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
      -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## 使用

### 方式一：一键脚本（推荐，双击即可）

双击 **`start.bat`**：
- 自动请求管理员权限并运行；
- 卡顿时按 **F8** 打点，结束按 **F12**（或 Ctrl+C）；
- 退出时**控制台直接输出根因摘要**（免 Python），数据保存到 `logs/<时间戳>/`。

### 方式二：手动运行

1. **以提升权限（管理员身份）**运行（ETW 采集需要管理员权限）：
   ```bat
   FrameDropTracer.exe
   ```
   可选：先复制 `config.example.ini` 为 `config.ini` 并按需修改，然后
   ```bat
   FrameDropTracer.exe config.ini
   ```

2. 启动游戏，正常玩第一局。

3. **感觉卡顿时按 F8 打点**（记录精确时间戳）；结束按 **F12** 或 **Ctrl+C** 正常退出。

4. 数据保存在 exe 同级的 `logs/<启动时间戳>/` 目录下（相对路径以 exe 所在目录为基准）。

> 退出时会打印简要摘要（采集时长/卡顿次数/IO 峰值进程/磁盘队列/CPU频率/温度 + 初步根因提示），
> 无需 Python 即可看到初步结论；详细四选一结论再运行 `analyze.py`。

### 命令行参数（覆盖配置文件）
```
--config <path>     配置文件
--interval <ms>     采样间隔（默认 500）
--output <dir>      输出目录（默认 logs）
--duration <sec>    运行时长，0=直到手动停止
--top <n>           记录进程数（默认 40）
--focus <names>     关注进程名，分号分隔
--no-frametime      关闭帧时间采集
--no-events         关闭进程事件采集
--no-gpu / --no-network  关闭 GPU / 网络采集
--no-thermal        关闭散热/频率/显存采集
--no-window         关闭窗口/焦点采集
--help              帮助
```

## 输出文件字段说明

### system_metrics.csv（系统级）
- `elapsed_ms`：自启动经过的毫秒（统一时间轴）
- `wallclock`：绝对时间 `YYYY-MM-DD HH:MM:SS.mmm`
- `cpu_total_pct`：CPU 总占用 %
- `mem_avail_mb / mem_committed_mb / mem_commit_limit_mb`：内存
- `cpu_dpc_pct / cpu_interrupt_pct`：DPC/中断时间占比（驱动级抖动排查，可用时）
- `ctx_switches_per_sec`：上下文切换率（可用时）
- `diskN_read_bps / diskN_write_bps`：第 N 块盘读写字节/秒（关键）
- `diskN_queue_len`：磁盘队列长度（高 = 磁盘忙，判断 IO 瓶颈的关键）
- `diskN_active_pct`：磁盘活动时间 %
- `diskN_avg_read_ms / diskN_avg_write_ms`：磁盘平均读/写响应时间（无盘延迟量化，可用时）
- `gpu_3d_max_pct / net_total_bps`：GPU/网络（可用时）

### process_metrics.csv（进程级，Top-N）
- `pid / name / path`：进程标识
- `cpu_pct`：单核基准 CPU 占用（多线程进程可 >100）
- `working_set_kb / private_kb`：内存
- `io_read_bps / io_write_bps`：该进程磁盘读写字节/秒（**定位"谁在扫盘"的关键**）
- `page_faults_per_sec`：页故障/秒（识别内存压力/硬缺页卡顿）
- `threads`：线程数
- `is_focus`：是否命中关注进程名单

### frametimes.csv（帧时间 + CPU/GPU 归因）
- `frame_ms`：相邻两帧的**呈现**间隔（毫秒，同一进程同一呈现流）；呈现间隔超过**该流空闲阈值**视为应用空闲，
  重开一轮统计、**不输出该帧**，因此不会出现几百秒的"帧时间"。
  阈值 = `max(frame_idle_reset_ms, 该流基线中位数 × 4)`：2Hz 刷新的窗口掉一帧是 1054ms，
  若沿用固定 1000ms 会被当成空闲而掩盖真实掉帧
- `submit_frame_ms`：相邻两帧的**提交**间隔（本帧 Start − 上一帧 Start，毫秒）——反映 CPU 侧节奏。
  该列在**呈现侧计算**，因此即使 `PresentHistory_Start(171)` 事件的 PID 为 0 也能得出
- `submit_to_present_ms`：该帧的提交到呈现延迟（按 PresentHistory `Token` **全局配对**，
  无 Token 时回退到流内 FIFO）——反映 GPU/呈现管线
- `stutter`：是否卡顿（1/0）。判定为 **相对该流自身基线的离群值**：
  `frame_ms > max(frame_stutter_ms, 该流近期中位数 × frame_stutter_ratio)`（`frame_stutter_ms` 默认 20ms，仅作噪声下限），
  且要求该流**具备渲染流资格**：已见 ≥20 帧、基线中位数 ≤250ms（≥4fps 的连续呈现）。
  扫描器/托盘程序几百毫秒一次的偶发 Present 不计入卡顿统计——实测这类进程曾以 262 帧产生 239 次"卡顿"，
  占全部卡顿的 70%，把最差帧时间抬到 993ms
- `pid = 0/4` 的事件（系统上下文、无真实进程）不落盘，避免多个应用的呈现事件混在一起
- 若一条 `submit_frame_ms` 都没有，摘要会显式告警「CPU/GPU 归因不可用」，
  `etw_diag_frametime.txt` 末尾的「逐事件统计」会给出各事件 ID 的到达数，便于判断是 `171` 没到还是配对失败

**CPU/GPU 归因判读**：
- `submit_frame_ms` 抖动、`submit_to_present_ms` 稳定 → **CPU 被抢**（如反外挂抢 CPU）；
- `submit_frame_ms` 稳定、`submit_to_present_ms` 变大 → **GPU 渲染慢 / 着色器编译**；
- 两者都稳、但磁盘队列高 → **IO 争用**（配合 process_metrics / file_io_hotspots 定位）。

### events.csv（进程事件）
- `event_type`：`start` / `end`
- `pid / name`：进程 ID 与名称（极短命进程 name 可能为空）

### file_io_hotspots.csv（文件级 IO 热点，按窗口聚合 Top-N）
每个冲刷窗口（默认 5s）输出一次，按 `read_bytes + write_bytes` 降序取前 N：
- `elapsed_ms / wallclock`：该窗口的**起始**时刻（不是冲刷时刻，便于与采样数据按窗口对齐）
- `pid / process_name`：发起 IO 的进程；`pid=0` 为系统上下文，`process_name` 记为 `System`
- `file_path`：被读写的文件路径（已尽力从 NT 设备路径转为 DOS 盘符路径，形如 `C://Games//...`）
- `read_bytes / write_bytes / event_count`：该窗口内累计读写字节数与操作次数

文件名关联率的现实边界：只有**采集开始后**打开的文件句柄才有 `NameCreate` 映射，
采集前已加载的游戏资源不会被映射；实测 30 分钟混合负载下关联率约 8%，
因此该表是"能看到的祸首"而非全量账本，定位不到时请结合 `process_metrics` 的 IO 排行。

**这正是定位"反外挂扫盘"的关键证据**——直接能看到哪个进程在疯狂读写哪些文件/目录。

事件识别说明：现代 Windows（19041+）的 `Microsoft-Windows-Kernel-File` 事件 ID 为
`10=NameCreate / 15=Read / 16=Write`，旧版为 `0/35/36`，字段名也由 `IoSize` 变为 `IOSize`、
NameCreate 用 `FileKey` 而非 `FileObject`。采集端**不写死 ID**，而是读取 provider 清单中的
Task 名与属性名自适应识别，并把首次识别结果写入 `etw_diag_fileio.txt`（帧时间侧为
`etw_diag_frametime.txt`），便于在字段再次变化时快速定位。

### thermal.csv（散热/频率/显存，默认每 2s 采样）
用于识别**散热降频 / 功耗墙 / 显存压力**导致的掉帧：
- `cpu_perf_pct`：CPU 当前频率相对标称基频的百分比（**睿频时可 >100**；判读应与**自身基线**对比，
  明显低于基线才说明正在降频/撞功耗墙，而非简单以 100% 为界）
- `cpu_temp_c`：CPU 温度（WMI ACPI 热区，桌面机可能为空）
- `gpu_vram_dedicated_mb / gpu_vram_shared_mb / gpu_vram_committed_mb`：GPU 专用/共享/已提交显存占用（显存爆掉会导致纹理换页卡顿）
- `gpu_temp_c`：GPU 温度（NVML，**仅 NVIDIA**）
- `gpu_clock_mhz`：GPU 图形时钟（NVML，**仅 NVIDIA**）

判读：掉帧时刻 `cpu_perf_pct` 明显低于 100% 或温度飙高 = 散热/功耗墙；显存占用接近上限 = 显存压力。

### window_focus.csv（窗口/焦点/显示模式，默认每 1s 采样）
用于证明**"游戏是否被踢出前台 / 是否切换了显示模式"**：
- `fg_pid / fg_process / fg_title`：前台窗口的 PID、进程名、标题
- `fullscreen`：前台窗口是否覆盖整个屏幕（全屏启发式）
- `dwm_composed`：DWM 是否开启合成（无边框窗口化时通常为 1）
- `screen_width / screen_height / refresh_rate`：当前分辨率与刷新率（变化即记录）

> 注意：GPU 频率/温度依赖 NVIDIA 驱动自带的 `nvml.dll`（运行时动态加载，无需额外安装）；
> AMD/Intel 显卡无内置 SDK 时这两项为空，但 CPU 频率百分比与显存占用仍可用。

## 分析思路（配合 Excel / Python）

### 方式一：自动分析脚本（推荐）

```bash
python3 analyze.py logs/<时间戳>/ --top 10
```

脚本会自动：识别卡顿窗口 → 对齐进程/文件 IO/散热数据 → **输出 CPU/GPU/IO/散热 四选一的根因结论**
（含"卡顿期 vs 正常期"对比、逐窗口证据、嫌疑进程/文件 Top），结果保存为 `analysis_report.txt`。

判定与数据质量规则（重要）：
- 卡顿按**进程自身基线**判定：`frame_ms > max(--stutter-threshold, 该进程中位数 × --stutter-ratio)`（阈值默认 20ms，仅作噪声下限），
  并只统计**连续呈现流**（≥20 帧且中位数 ≤250ms），与采集端判据一致；
  报告把"连续呈现流 / 全部帧（含非渲染流）"分两行给出，避免 2Hz 浏览器动画把均值抬到几百毫秒；
- 呈现间隔 > `--idle-reset`（默认 1000ms）视为空闲，不参与统计；`pid=0/4` 的系统事件被排除；
- 每个窗口只取该窗口内**主导呈现进程**做 CPU/GPU 归因，基线也只用该进程的数据；
- **退化数据防护**：离群帧过密、合并后窗口覆盖超过 `--max-window-coverage`（默认 50%）时，
  改为只分析最严重的 `--max-windows` 个离群帧（各取 ±1s 邻域），并在报告顶部明确告警；
- 基线无效或正常期 IO 过小时，倍率显示 `N/A` 而非天文数字；
- 报告会输出"数据质量提示"，例如 `file_io_hotspots.csv` 为空、帧数据混杂、缺少提交/呈现分离数据等。

根因判定依据：
- **散热降频/功耗墙**：卡顿窗口内 `cpu_perf_pct` 明显低于基线，或 CPU 温度超阈值；
- **GPU渲染慢/着色器编译**：`submit_frame_ms` 正常、`submit_to_present_ms` 明显变大；
- **CPU争用**：`submit_frame_ms` 明显变大（提交被延迟）且无高磁盘负载；
- **IO争用**：提交被延迟 + 磁盘队列高 + 某进程高 IO（反外挂扫盘的典型特征）。

阈值可通过 `--cpu-perf-drop / --cpu-temp / --submit-ratio / --present-ratio / --disk-queue-thresh /
--stutter-ratio / --idle-reset / --window-margin / --max-window-coverage` 调整。

### 方式二：手动分析

1. 打开 `frametimes.csv`，找到 `stutter=1` 的时间段（或用 `marks.csv` 的打点时刻）。
2. 记下这些时刻的 `elapsed_ms` 或 `wallclock`。
3. 在 `process_metrics.csv` 中筛选**同一时间窗口**，按 `io_read_bps + io_write_bps` 或 `cpu_pct` 降序——
   占用最高的那个进程通常就是元凶（常见是反外挂/安全进程在扫盘）。
4. 用 `file_io_hotspots.csv` 在同一时间窗口内查看该进程**具体在读哪些文件/目录**，坐实"扫盘"行为。
5. 用 `system_metrics.csv` 的 `diskN_queue_len` 确认当时磁盘确实处于高负载。

## 关键说明与限制

- **管理员权限**：ETW（进程事件、帧时间、文件 IO）需要管理员，未提权时这些功能会失败并给出提示，其余采集仍可工作。
- **帧时间路径覆盖**：帧时间基于 DxgKrnl 的 `PresentHistory_Start`(0xAB) / `PresentHistory_Info`(0xAC)
  与 `Present_Info`(0xB8)。其中 `Present_Info` 的 provider 清单**不含 ProcessId 字段**，ETW 头里
  PID 为 0/4 时无法归属到真实进程，这类事件会被丢弃并计入摘要的"无法归属"计数；
  因此个别仅走内核呈现路径的应用（如部分 Vulkan/OpenGL 程序）可能没有帧时间数据，以摘要计数为准。
- **多交换链应用**：DxgKrnl 呈现事件不含交换链标识，采集端只能按 (进程, 适配器 hAdapter) 分流；
  同一进程内多条交换链（常见于浏览器）仍可能混入同一条流，1ms 内重复事件会被去重，
  但严格区分需依赖 DXGI 层事件（当前未接入）。游戏类单交换链应用不受影响。
- **文件名校验**：文件名来自 `NameCreate` 事件，只覆盖**采集开始后**打开的文件；
  已在采集前打开的长生命周期文件（如游戏已加载的资源）不会被映射，热点可能偏低。
  若需完整文件级归因，建议在启动游戏前开始采集。
- **退出耗时**：停止时先钉住数据截止时间（此后到达的 ETW 事件直接丢弃），再按顺序关闭各采集器；
  ETW 消费线程与热键线程均为**有界等待**（5s / 3s），任一环节超时只告警不挂死。
  实测曾出现 `CloseTrace` 后 `ProcessTrace` 长时间不返回、进程在关闭阶段停留 30 分钟且
  ETW 继续把数据写到 `--duration` 之外的情况，故改为「先 `ControlTrace(STOP)` 停会话 → 再关闭 →
  有界等待」；单步耗时 ≥200ms 时会打印 `[time] 关闭 xxx N ms`，便于定位慢在哪一步。
- **帧时间/事件时间戳**：会话按系统时间时钟（100ns）采集，启动时会读取 `PerfFreq` 校验，
  帧时间按实际时钟频率换算，避免时钟类型差异导致的计算错误。
- **文件 IO 热点开销**：启用后会在内核层捕获所有进程的读/写事件，事件量大、有一定 CPU 开销；
  若不需要可用 `--no-fileio` 或配置 `enable_file_io_hotspot=false` 关闭。文件路径为尽力转换，
  个别无法映射的卷会保留 `\Device\HarddiskVolumeN\...` 原样；文件名为 TDH 按属性类型解析
  （兼容 null 结尾 / counted 字符串），首次使用仍建议实机核对。工具自身写盘已过滤，不进入热点统计。
- **进程 CPU% 口径**：为单核基准（多线程可 >100），与任务管理器"归一化到 100%"口径不同。
- **同名进程区分**：用 PID 区分；`events.csv` 中极短命进程的名称可能为空（可用 PID 与 process_metrics 对齐）。
- **自身开销**：工具自身进程也会出现在记录中，分析时可按进程名排除 `FrameDropTracer.exe`。
- **突发采样触发条件**：突发采样依赖 `Current Disk Queue Length` 超阈值。NVMe / 带写缓存的高速盘
  在多数场景下队列长度瞬时值接近 0（实测 1.9GB/s 写入时仍多为 0），突发采样可能长期不触发；
  此类机器建议直接以 `diskN_active_pct`、`diskN_avg_write_ms` 与进程 IO 排行判读 IO 压力。
- **编译与验证状态**：MinGW-w64（GCC 13.1）+ CMake/Ninja，`-Wall -Wextra` 零告警。
  ETW 解析逻辑用 `tests/` 下的合成事件探针验证（不需提权）：Kernel-File 的
  `FileKey/IOSize` 字段解析、文件聚合、NT→DOS 路径与窗口标签，以及 DxgKrnl 的 Token 全局配对、
  渲染流资格判据、逐流空闲阈值、PID 过滤均通过；
  `analyze.py` 的 CPU/GPU/IO 归因、退化防护、N/A 处理用合成数据与历史数据验证。
  **真实 ETW 会话的落盘结果仍需一次提权运行确认**（`etw_diag_*.txt` 会记录实际字段名）。

## 目录结构

```
FrameDropTracer/
├── CMakeLists.txt
├── config.example.ini
├── README.md
├── start.bat                一键启动（自动提权）
├── analyze.py               自动化分析脚本（对齐卡顿与资源占用，输出四选一根因）
├── bin/                     已编译的 64 位可执行文件
└── src/
    ├── main.cpp              主控/采样循环/突发采样/退出摘要
    ├── util.h                时间/字符串/CSV 工具
    ├── config.h              INI 配置
    ├── writer.h/.cpp         CSV 写入器（UTF-8 BOM）
    ├── process_name_cache.h  PID→进程名缓存
    ├── pdh_util.h            PDH 封装
    ├── system_info.h/.cpp    静态信息（WMI）
    ├── system_metrics.h/.cpp 系统级指标
    ├── process_metrics.h/.cpp进程级指标
    ├── etw_session.h/.cpp    ETW 会话
    ├── event_collector.h/.cpp进程事件
    ├── frame_time.h/.cpp     帧时间（含 CPU/GPU 归因）
    ├── file_io_collector.h/.cpp 文件级 IO 热点
    ├── thermal_metrics.h/.cpp 散热/频率/显存（PDH+WMI+NVML）
    ├── window_focus.h/.cpp   窗口/焦点/显示模式
    └── marker.h/.cpp         热键
```
