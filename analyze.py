#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
FrameDropTracer 自动分析脚本

对齐"卡顿区间"与"进程/文件 IO/散热"，输出 CPU/GPU/IO/散热 四选一的根因结论。

设计要点（相比早期版本）：
1. 卡顿判定按"进程自身基线"判断离群值，而不是全局 50ms 固定阈值——
   浏览器/输入法几秒刷新一次不是掉帧，旧算法会把它算成 90% 卡顿。
2. 每个卡顿窗口只取该窗口的主导呈现进程做 CPU/GPU 归因，
   避免把多个进程的呈现流混在一起算基线。
3. 空闲间隔（> --idle-reset）不计入帧时间统计。
4. 退化数据防护：卡顿窗口覆盖时长超过 --max-window-coverage 时，
   只分析最严重的若干窗口并明确告警，而不是把所有帧合并成一个"全程窗口"。
5. 缺少有效基线时比率显示 N/A，不再出现 1e13x 这类无意义倍率。

用法:
  python analyze.py <数据目录> [选项]

选项:
  --stutter-threshold 20     卡顿阈值下限(ms)，最终阈值取 max(该值, 基线×倍数)
  --stutter-ratio 3.0        超过进程自身基线中位数的倍数才算离群
  --idle-reset 1000          呈现间隔超过该值视为空闲，不计入帧统计(ms)
  --merge-gap 2000           合并卡顿窗口的最大间隔(ms)
  --hotspot-interval 5000    文件IO热点聚合窗口(ms)
  --window-margin 1000       归因时向卡顿窗口两侧扩展的毫秒数(进程/系统指标)
  --submit-ratio 1.5         提交帧间隔超基线倍数 -> CPU 侧延迟
  --present-ratio 1.5        提交到呈现延迟超基线倍数 -> GPU 侧延迟
  --cpu-perf-drop 15         cpu_perf_pct 较基线下降(百分点) -> 散热降频
  --cpu-temp 85              CPU 温度阈值(°C) -> 散热
  --disk-queue-thresh 8.0    磁盘队列长度阈值 -> IO 争用
  --max-window-coverage 0.5  卡顿窗口总时长占比上限，超过则只分析最严重窗口
  --max-windows 12           覆盖超限时保留的窗口数
  --top 10                   每类输出 Top N
  --no-detail                只输出根因结论与嫌疑排行，不输出逐窗口明细
"""
import argparse
import csv
import json
import os
import sys
from collections import Counter, defaultdict

# ---------------------------------------------------------------------------

def load_csv(path):
    if not os.path.exists(path):
        return []
    try:
        with open(path, "r", encoding="utf-8-sig", newline="") as f:
            return list(csv.DictReader(f))
    except Exception as e:
        print("[warn] 读取 %s 失败: %s" % (path, e), file=sys.stderr)
        return []

def load_json(path):
    if not os.path.exists(path):
        return {}
    try:
        with open(path, "r", encoding="utf-8-sig") as f:
            return json.load(f)
    except Exception:
        return {}

def fnum(s, default=0.0):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default

def inum(s, default=0):
    try:
        return int(float(s))
    except (TypeError, ValueError):
        return default

def fmt_ms(ms):
    return "%.1fms" % ms

def fmt_mb(bs):
    return "%.1fMB" % (bs / 1048576.0)

def fmt_bps(bps):
    return "%.1fMB/s" % (bps / 1048576.0)

def fmt_ratio(v):
    return "N/A" if v is None else "%.2fx" % v

def avg_positive(rows, col, min_valid=0.1):
    """列均值；只取 >= min_valid 的值（过滤 0 与明显无物理意义的极小值）"""
    vals = [fnum(r.get(col, 0)) for r in rows]
    vals = [v for v in vals if v >= min_valid]
    return (sum(vals) / len(vals)) if vals else None

def median(vals):
    v = sorted(vals)
    if not v:
        return 0.0
    return v[len(v) // 2]

# ---------------------------------------------------------------------------
# 帧时间画像：按进程统计，用于相对卡顿判定与窗口主导进程选择

def build_profiles(frametimes, idle_reset):
    """返回 {pid: {name,n,median,p95,max,frames:[(t,ms)]}}"""
    by = defaultdict(list)
    names = {}
    for r in frametimes:
        pid = r.get("pid", "")
        fm = fnum(r.get("frame_ms", 0))
        if fm <= 0 or fm > idle_reset:
            continue  # 空闲间隔/无效值不计入
        if r.get("name"):
            names[pid] = r.get("name")
        by[pid].append((fnum(r.get("elapsed_ms", 0)), fm))

    profiles = {}
    for pid, items in by.items():
        if pid in ("0", "4"):
            continue  # System Idle / System 不是真实呈现进程，旧数据里常混入大量事件
        fms = sorted(x[1] for x in items)
        n = len(fms)
        med = fms[n // 2]
        profiles[pid] = {
            "name": names.get(pid, "?"),
            "n": n,
            "median": med,
            "p95": fms[min(n - 1, int(n * 0.95))],
            "max": fms[-1],
            "frames": items,
            # 连续呈现流判据（与采集端一致）：≥20 帧且基线中位数 ≤250ms。
            # 扫描器/托盘程序的稀疏 Present 不参与卡顿统计。
            "render": n >= 20 and med <= 250.0,
        }
    return profiles

def stutter_points(frametimes, profiles, threshold, ratio, idle_reset):
    """按进程自身基线判定离群帧。返回 [(t, 严重度, pid)]，严重度 = 帧时间 / 自身基线"""
    pts = []
    for r in frametimes:
        t = fnum(r.get("elapsed_ms", 0))
        fm = fnum(r.get("frame_ms", 0))
        if t <= 0 or fm <= 0 or fm > idle_reset:
            continue
        pid = r.get("pid", "")
        if pid in ("0", "4"):
            continue  # System Idle / System 不是真实呈现进程
        prof = profiles.get(pid)
        if not prof or prof["n"] < 8 or not prof.get("render"):
            continue
        limit = max(threshold, prof["median"] * ratio)
        if fm > limit:
            base = prof["median"] if prof["median"] > 0 else 1.0
            pts.append((t, fm / base, pid))
    return pts

def collect_windows(points, merge_gap):
    points = sorted(points)
    if not points:
        return []
    windows = []
    start = prev = points[0]
    for t in points[1:]:
        if t - prev > merge_gap:
            windows.append((start, prev))
            start = t
        prev = t
    windows.append((start, prev))
    return windows

def in_any_window(t, windows, margin=0.0):
    """t 是否落在任一卡顿窗口内（可选向两侧扩展 margin）"""
    return any(w[0] - margin <= t <= w[1] + margin for w in windows)

def rows_in(rows, t0, t1):
    return [r for r in rows if t0 <= fnum(r.get("elapsed_ms", 0)) <= t1]

def col_max(rows, col):
    return max([fnum(r.get(col, 0)) for r in rows] + [0.0])

def col_min_positive(rows, col):
    vals = [fnum(r.get(col, 0)) for r in rows if fnum(r.get(col, 0)) > 0]
    return min(vals) if vals else 0.0

# ---------------------------------------------------------------------------

def classify(stats, args):
    """返回 (结论标签, 证据列表)"""
    ev = []

    # 1. 散热降频 / 功耗墙
    if stats["cpu_perf_drop"] is not None and stats["cpu_perf_drop"] >= args.cpu_perf_drop:
        ev.append("CPU频率较基线下降 %.0f 个百分点（正常 %.0f%% → 卡顿 %.0f%%）" %
                  (stats["cpu_perf_drop"], stats["cpu_perf_base"], stats["cpu_perf_win"]))
        return "散热降频/功耗墙", ev
    if stats["cpu_temp_max"] is not None and stats["cpu_temp_max"] >= args.cpu_temp:
        ev.append("CPU温度峰值 %.0f°C（阈值 %d°C）" % (stats["cpu_temp_max"], args.cpu_temp))
        return "散热降频/功耗墙", ev

    # 2. GPU 渲染慢 / 着色器编译
    if (stats["present_ratio"] is not None and stats["present_ratio"] >= args.present_ratio and
            (stats["submit_ratio"] is None or stats["submit_ratio"] < args.submit_ratio)):
        ev.append("提交→呈现延迟 %.1f 倍于基线（提交节奏正常，GPU/呈现管线慢）" % stats["present_ratio"])
        return "GPU渲染慢/着色器编译", ev

    # 3. CPU 提交延迟（CPU 被抢 或 线程被 IO 阻塞）
    if stats["submit_ratio"] is not None and stats["submit_ratio"] >= args.submit_ratio:
        ev.append("提交帧间隔 %.1f 倍于基线（CPU 侧提交被延迟）" % stats["submit_ratio"])
        if stats["disk_queue_peak"] >= args.disk_queue_thresh and stats["top_io_mbps"] > 1.0:
            ev.append("磁盘队列峰值 %.1f，进程 %s IO %.1fMB/s" %
                      (stats["disk_queue_peak"], stats["top_io_proc"], stats["top_io_mbps"]))
            return "IO争用（游戏线程被磁盘阻塞）", ev
        ev.append("嫌疑CPU进程 %s %.1f%%" % (stats["top_cpu_proc"], stats["top_cpu_pct"]))
        return "CPU争用", ev

    # 4. IO 争用兜底
    if stats["disk_queue_peak"] >= args.disk_queue_thresh and stats["top_io_mbps"] > 1.0:
        ev.append("磁盘队列峰值 %.1f，进程 %s IO %.1fMB/s" %
                  (stats["disk_queue_peak"], stats["top_io_proc"], stats["top_io_mbps"]))
        return "IO争用", ev

    if stats["submit_ratio"] is None and stats["present_ratio"] is None:
        ev.append("该窗口主导进程无有效的提交/呈现分离数据，无法区分 CPU/GPU 侧")
    return "复合/待定（需结合逐窗口明细人工判断）", ev

# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description="FrameDropTracer 分析脚本")
    ap.add_argument("datadir", help="数据目录，如 logs/20261210_120000/")
    ap.add_argument("--stutter-threshold", type=float, default=20.0,
                    help="卡顿阈值下限：最终阈值 = max(该值, 进程基线中位数×--stutter-ratio)")
    ap.add_argument("--stutter-ratio", type=float, default=3.0)
    ap.add_argument("--idle-reset", type=float, default=1000.0)
    ap.add_argument("--merge-gap", type=float, default=2000.0)
    ap.add_argument("--hotspot-interval", type=float, default=5000.0)
    ap.add_argument("--window-margin", type=float, default=1000.0)
    ap.add_argument("--submit-ratio", type=float, default=1.5)
    ap.add_argument("--present-ratio", type=float, default=1.5)
    ap.add_argument("--cpu-perf-drop", type=float, default=15.0)
    ap.add_argument("--cpu-temp", type=float, default=85.0)
    ap.add_argument("--thermal-margin", type=float, default=3000.0,
                    help="thermal 采样稀疏，判定散热时向卡顿窗口两侧扩展的毫秒数")
    ap.add_argument("--disk-queue-thresh", type=float, default=8.0)
    ap.add_argument("--max-window-coverage", type=float, default=0.5)
    ap.add_argument("--max-windows", type=int, default=12)
    ap.add_argument("--top", type=int, default=10)
    ap.add_argument("--no-detail", action="store_true")
    args = ap.parse_args()

    d = args.datadir.rstrip("/\\")
    if not os.path.isdir(d):
        print("[error] 目录不存在: %s" % d)
        sys.exit(1)

    frametimes = load_csv(os.path.join(d, "frametimes.csv"))
    proc_rows = load_csv(os.path.join(d, "process_metrics.csv"))
    hotspot_rows = load_csv(os.path.join(d, "file_io_hotspots.csv"))
    sys_rows = load_csv(os.path.join(d, "system_metrics.csv"))
    thermal_rows = load_csv(os.path.join(d, "thermal.csv"))
    marks = load_csv(os.path.join(d, "marks.csv"))
    winfocus = load_csv(os.path.join(d, "window_focus.csv"))
    cfg = load_json(os.path.join(d, "config_snapshot.json"))

    if not proc_rows and not frametimes:
        print("[error] 未找到 process_metrics.csv / frametimes.csv，无法分析")
        sys.exit(1)

    warnings = []
    if cfg.get("enable_frame_time") and not frametimes:
        warnings.append("enable_frame_time=true 但 frametimes.csv 为空：ETW 会话可能未启动（需管理员权限）")
    if cfg.get("enable_file_io_hotspot") and not hotspot_rows:
        warnings.append("file_io_hotspots.csv 为空：文件级 IO 事件未落盘（检查管理员权限与事件字段适配，见 etw_diag_fileio.txt）")
    if frametimes:
        sub_ok = sum(1 for r in frametimes if r.get("submit_frame_ms"))
        if sub_ok == 0:
            warnings.append("submit_frame_ms 全部为空：未取得 PresentHistory_Start(171) 配对，"
                            "CPU 与 GPU 无法区分，根因只能依据 CPU/IO/散热信号判定"
                            "（采集端会在 etw_diag_frametime.txt 记录逐事件到达统计）")
        elif 100.0 * sub_ok / len(frametimes) < 50.0:
            warnings.append("submit_frame_ms 覆盖率仅 %.0f%%，CPU/GPU 归因可靠性下降" %
                            (100.0 * sub_ok / len(frametimes)))

    profiles = build_profiles(frametimes, args.idle_reset)
    details = stutter_points(frametimes, profiles, args.stutter_threshold,
                             args.stutter_ratio, args.idle_reset)
    hits = Counter(pid for _, _, pid in details)
    mark_points = [fnum(r.get("elapsed_ms", 0)) for r in marks if fnum(r.get("elapsed_ms", 0)) > 0]
    windows = collect_windows([t for t, _, _ in details] + mark_points, args.merge_gap)

    # ---- 退化数据防护：窗口覆盖过长时只保留最严重的若干窗口 ----
    span = 0.0
    for rows in (frametimes, proc_rows, sys_rows):
        if rows:
            span = max(span, max(fnum(r.get("elapsed_ms", 0)) for r in rows))
    covered = sum(t1 - t0 for t0, t1 in windows)
    coverage = (covered / span) if span > 0 else 0.0
    if windows and coverage > args.max_window_coverage:
        # 退化数据：离群帧过于密集，合并后会拉成覆盖全程的巨型窗口。
        # 改为以最严重的若干离群帧为中心，各开一个 ±1s 的邻域做归因。
        chosen = []
        for t, _sev, _pid in sorted(details, key=lambda x: -x[1]):
            if all(abs(t - c) > 5000 for c in chosen):
                chosen.append(t)
            if len(chosen) >= args.max_windows:
                break
        if not chosen:
            chosen = mark_points[:args.max_windows]
        half = min(2000.0, args.merge_gap / 2.0)
        if chosen:
            windows = sorted((max(0.0, t - half), t + half) for t in chosen)
            warnings.append("离群帧过于密集（原合并窗口覆盖 %.0f%% 采集时长），已改为只分析最严重的 %d 个离群帧（各取 ±%.0fs 邻域）；"
                            "此类数据通常意味着采样进程混杂或呈现流未按进程隔离" %
                            (coverage * 100.0, len(windows), half / 1000.0))
        else:
            windows = []
        coverage = (sum(t1 - t0 for t0, t1 in windows) / span) if span > 0 else 0.0

    lines = []
    def emit(s=""):
        lines.append(s)

    emit("=" * 72)
    emit("FrameDropTracer 分析报告")
    emit("数据目录: %s" % d)
    emit("=" * 72)

    # ---------- 数据质量提示 ----------
    if warnings:
        emit("")
        emit("## 数据质量提示")
        for w in warnings:
            emit("  [!] %s" % w)

    # ---------- 总体概况 ----------
    emit("")
    emit("## 总体概况")
    if frametimes:
        valid = [fnum(r.get("frame_ms", 0)) for r in frametimes if 0 < fnum(r.get("frame_ms", 0)) <= args.idle_reset]
        # 主口径：连续呈现流（≥20 帧且基线 ≤250ms）。浏览器的 2Hz 动画、扫描器的
        # 稀疏 Present 不属于"渲染帧"，混入后会把均值抬到几百毫秒，必须先剔除。
        render_valid = [fm for pid, p in profiles.items() if p.get("render") for _, fm in p["frames"]]
        if render_valid:
            rv = sorted(render_valid)
            emit("  连续呈现流: %d 帧   中位数 %.2fms   P95 %.1fms   最差 %.1fms" %
                 (len(rv), median(rv), rv[min(len(rv) - 1, int(len(rv) * 0.95))], rv[-1]))
            emit("  >%.0fms 的帧(渲染流): %d（%.1f%%）" %
                 (args.stutter_threshold,
                  sum(1 for v in rv if v > args.stutter_threshold),
                  100.0 * sum(1 for v in rv if v > args.stutter_threshold) / max(1, len(rv))))
        non_render = len(valid) - len(render_valid)
        if valid:
            emit("  全部帧(含非渲染流): %d 帧   平均 %.2fms   中位数 %.2fms   最差 %.1fms" %
                 (len(valid), sum(valid) / len(valid), median(valid), max(valid)))
        if non_render > 0:
            emit("  其中非渲染流: %d 帧（%.0f%%，稀疏呈现/帧数不足，不计入卡顿判定）" %
                 (non_render, 100.0 * non_render / max(1, len(valid))))
        if not render_valid:
            emit("  [!] 未发现连续呈现流：可能采集期间没有正在渲染的程序（游戏/播放器），"
                 "此时卡顿结论仅来自手动打点")
    else:
        emit("  (无 frametimes 数据，跳过帧时间统计)")
    emit("  卡顿窗口数: %d   窗口覆盖: %.0f%%" % (len(windows), coverage * 100.0))
    if marks:
        emit("  手动打点数: %d" % len(marks))
    if winfocus:
        fg = Counter(r.get("fg_process", "") for r in winfocus if r.get("fg_process"))
        emit("  前台进程采样 Top3: %s" % ", ".join("%s(%d)" % kv for kv in fg.most_common(3)))

    # ---------- 帧时间按进程 ----------
    if profiles:
        emit("")
        emit("## 帧时间按进程（Top %d，按帧数）" % args.top)
        emit("  %-26s %6s %9s %9s %9s %8s %6s" % ("进程", "帧数", "中位数", "P95", "最差", "离群帧", "流类型"))
        for pid, p in sorted(profiles.items(), key=lambda kv: -kv[1]["n"])[:args.top]:
            pct = 100.0 * hits.get(pid, 0) / p["n"] if p["n"] else 0.0
            emit("  %-26s %6d %8.1fms %8.1fms %8.1fms %7.1f%% %6s" %
                 (p["name"][:26], p["n"], p["median"], p["p95"], p["max"], pct,
                  "渲染" if p.get("render") else "稀疏"))

    if not windows:
        emit("")
        emit("未检测到卡顿窗口（无相对基线离群帧，且无手动打点）。")
        emit("")
        emit("## 全程进程 IO/CPU Top（无卡顿窗口，仅供参考）")
        proc_totals = defaultdict(lambda: [0.0, 0.0, 0, ""])
        for r in proc_rows:
            pid = r.get("pid", "")
            io = fnum(r.get("io_read_bps", 0)) + fnum(r.get("io_write_bps", 0))
            cpu = fnum(r.get("cpu_pct", 0))
            p = proc_totals[pid]
            p[0] += io; p[1] += cpu; p[2] += 1; p[3] = r.get("name", "")
        ranked = sorted(proc_totals.items(), key=lambda kv: kv[1][0], reverse=True)[:args.top]
        for pid, (io, cpu, n, name) in ranked:
            emit("    %-28s avg_io=%s  avg_cpu=%.1f%%" % (name, fmt_bps(io / n), cpu / n))
        _write(d, lines)
        return

    # ---------- 逐窗口分类 ----------
    window_labels = []
    window_details = []
    disk_cols = [c for c in sys_rows[0].keys() if c.endswith("_queue_len")] if sys_rows else []

    for i, (t0, t1) in enumerate(windows):
        wft = rows_in(frametimes, t0, t1)
        wthermal = [r for r in thermal_rows
                    if t0 - args.thermal_margin <= fnum(r.get("elapsed_ms", 0)) <= t1 + args.thermal_margin]
        # 归因窗口向两侧扩展 margin：磁盘队列尖峰常常紧跟在卡顿之后
        wproc = rows_in(proc_rows, t0 - args.window_margin, t1 + args.window_margin)
        wsys = rows_in(sys_rows, t0 - args.window_margin, t1 + args.window_margin)

        # 主导呈现进程：窗口内有效帧最多的进程
        frame_pids = Counter(r.get("pid", "") for r in wft if fnum(r.get("frame_ms", 0)) > 0)
        dom_pid = frame_pids.most_common(1)[0][0] if frame_pids else None
        dom_name = profiles.get(dom_pid, {}).get("name", "?") if dom_pid is not None else "?"

        # 该进程的正常期基线
        base_rows = [r for r in frametimes
                     if r.get("pid", "") == dom_pid and 0 < fnum(r.get("frame_ms", 0)) <= args.idle_reset
                     and not in_any_window(fnum(r.get("elapsed_ms", 0)), windows)]
        base_submit = avg_positive(base_rows, "submit_frame_ms")
        base_present = avg_positive(base_rows, "submit_to_present_ms")

        submit_win = avg_positive(wft, "submit_frame_ms")
        present_win = avg_positive(wft, "submit_to_present_ms")
        submit_ratio = (submit_win / base_submit) if (base_submit and submit_win) else None
        present_ratio = (present_win / base_present) if (base_present and present_win) else None

        # 散热（只取非窗口的 thermal 行做基线，避免被卡顿期污染）
        base_perf_rows = [r for r in thermal_rows
                          if not in_any_window(fnum(r.get("elapsed_ms", 0)), windows)]
        perf_base = avg_positive(base_perf_rows, "cpu_perf_pct", min_valid=1.0)
        perf_vals = [fnum(r.get("cpu_perf_pct", 0)) for r in wthermal if fnum(r.get("cpu_perf_pct", 0)) > 0]
        perf_win = min(perf_vals) if perf_vals else None
        cpu_perf_drop = (perf_base - perf_win) if (perf_base and perf_win) else None
        cpu_temp_vals = [fnum(r.get("cpu_temp_c", 0)) for r in wthermal if fnum(r.get("cpu_temp_c", 0)) > 0]
        cpu_temp_max = max(cpu_temp_vals) if cpu_temp_vals else None

        # 磁盘队列
        disk_queue_peak = 0.0
        for c in disk_cols:
            disk_queue_peak = max(disk_queue_peak, col_max(wsys, c))

        # 窗口内进程 IO/CPU Top
        proc_io = defaultdict(lambda: [0.0, 0.0, 0, ""])
        for r in wproc:
            pid = r.get("pid", "")
            io = fnum(r.get("io_read_bps", 0)) + fnum(r.get("io_write_bps", 0))
            cpu = fnum(r.get("cpu_pct", 0))
            p = proc_io[pid]
            p[0] += io; p[1] += cpu; p[2] += 1; p[3] = r.get("name", "")
        top_io = sorted(proc_io.items(), key=lambda kv: kv[1][0], reverse=True)
        top_cpu = sorted(proc_io.items(), key=lambda kv: kv[1][1], reverse=True)
        top_io_proc = top_io[0][1][3] if top_io else "?"
        top_io_mbps = (top_io[0][1][0] / top_io[0][1][2] / 1048576.0) if top_io and top_io[0][1][2] else 0.0
        top_cpu_proc = top_cpu[0][1][3] if top_cpu else "?"
        top_cpu_pct = (top_cpu[0][1][1] / top_cpu[0][1][2]) if top_cpu and top_cpu[0][1][2] else 0.0

        stats = {
            "submit_ratio": submit_ratio,
            "present_ratio": present_ratio,
            "disk_queue_peak": disk_queue_peak,
            "cpu_perf_drop": cpu_perf_drop,
            "cpu_perf_win": perf_win if perf_win is not None else 0.0,
            "cpu_perf_base": perf_base if perf_base is not None else 0.0,
            "cpu_temp_max": cpu_temp_max,
            "top_io_proc": top_io_proc,
            "top_io_mbps": top_io_mbps,
            "top_cpu_proc": top_cpu_proc,
            "top_cpu_pct": top_cpu_pct,
        }
        label, ev = classify(stats, args)
        window_labels.append(label)
        window_details.append((t0, t1, dom_pid, dom_name, label, ev, stats, wproc, wsys))

    # ---------- 根因结论 ----------
    emit("")
    emit("## 根因结论")
    counter = Counter(window_labels)
    total = len(window_labels)
    for label, cnt in counter.most_common():
        emit("  [%s] %d/%d 个窗口（%.0f%%）" % (label, cnt, total, 100.0 * cnt / total))
    dominant = counter.most_common(1)[0][0] if counter else "无"
    emit("")
    emit("  >>> 主要根因：%s" % dominant)
    if any(l.startswith("散热") for l in window_labels):
        emit("      （存在散热降频窗口，优先排查散热/电源策略）")

    # ---------- 逐窗口明细 ----------
    if not args.no_detail:
        emit("")
        emit("## 卡顿窗口明细")
        for i, (t0, t1, dom_pid, dom_name, label, ev, stats, wproc, wsys) in enumerate(window_details):
            emit("")
            emit("窗口%d: %s ~ %s (持续 %.1fs)  =>  %s" %
                 (i + 1, fmt_ms(t0), fmt_ms(t1), (t1 - t0) / 1000.0, label))
            emit("    主导呈现进程: %s (pid=%s)" % (dom_name, dom_pid if dom_pid is not None else "?"))
            for e in ev:
                emit("    证据: %s" % e)
            emit("    指标: 提交倍率=%s  呈现倍率=%s  磁盘队列峰值=%.1f" %
                 (fmt_ratio(stats["submit_ratio"]), fmt_ratio(stats["present_ratio"]),
                  stats["disk_queue_peak"]))

            proc_win = defaultdict(lambda: [0.0, 0.0, 0, ""])
            for r in wproc:
                pid = r.get("pid", "")
                io = fnum(r.get("io_read_bps", 0)) + fnum(r.get("io_write_bps", 0))
                cpu = fnum(r.get("cpu_pct", 0))
                p = proc_win[pid]
                p[0] += io; p[1] += cpu; p[2] += 1; p[3] = r.get("name", "")
            ranked_io = sorted(proc_win.items(), key=lambda kv: kv[1][0], reverse=True)[:args.top]
            emit("  -- 进程 IO Top --")
            for pid, (io, cpu, n, name) in ranked_io:
                if n == 0: continue
                emit("      %-28s avg_io=%s  avg_cpu=%.1f%%" % (name, fmt_bps(io / n), cpu / n))
            ranked_cpu = sorted(proc_win.items(), key=lambda kv: kv[1][1], reverse=True)[:args.top]
            emit("  -- 进程 CPU Top --")
            for pid, (io, cpu, n, name) in ranked_cpu:
                if n == 0: continue
                emit("      %-28s avg_cpu=%.1f%%  avg_io=%s" % (name, cpu / n, fmt_bps(io / n)))

            if hotspot_rows:
                file_win = defaultdict(lambda: [0, 0, ""])
                for r in hotspot_rows:
                    ms = fnum(r.get("elapsed_ms", 0))
                    if not (ms - args.hotspot_interval <= t1 and ms >= t0):
                        continue
                    pid = r.get("pid", "")
                    fpath = r.get("file_path", "")
                    bs = fnum(r.get("read_bytes", 0)) + fnum(r.get("write_bytes", 0))
                    f = file_win[(pid, fpath)]
                    f[0] += bs; f[1] += 1; f[2] = r.get("process_name", "")
                emit("  -- 文件热点 Top --")
                ranked_f = sorted(file_win.items(), key=lambda kv: kv[1][0], reverse=True)[:args.top]
                for (pid, fpath), (bs, n, name) in ranked_f:
                    emit("      %-24s %s   (%s)" % (name, fmt_mb(bs), fpath))

    # ---------- 嫌疑进程排行（卡顿期 vs 正常期） ----------
    emit("")
    emit("## 嫌疑进程排行（卡顿期 vs 正常期 对比）")
    proc_stutter = defaultdict(lambda: [0.0, 0.0, 0])
    proc_normal = defaultdict(lambda: [0.0, 0.0, 0])
    names = {}
    for r in proc_rows:
        t = fnum(r.get("elapsed_ms", 0))
        pid = r.get("pid", "")
        io = fnum(r.get("io_read_bps", 0)) + fnum(r.get("io_write_bps", 0))
        cpu = fnum(r.get("cpu_pct", 0))
        names[pid] = r.get("name", "")
        p = proc_stutter[pid] if in_any_window(t, windows) else proc_normal[pid]
        p[0] += io; p[1] += cpu; p[2] += 1

    all_pids = set(proc_stutter) | set(proc_normal)
    scored = []
    for pid in all_pids:
        si, sc, sn = proc_stutter[pid]
        ni, nc, nn = proc_normal[pid]
        s_io = si / sn if sn else 0.0
        n_io = ni / nn if nn else 0.0
        s_cpu = sc / sn if sn else 0.0
        n_cpu = nc / nn if nn else 0.0
        # 正常期 IO 太小时倍率无统计意义，直接标 N/A。
        # 实测桌面空载场景下正常期仅几 KB/s，17MB/s 的卡顿期会算出 1600x 这类
        # 无参考价值的倍率；门槛提到 64KB/s（约一张贴图/一小段日志的量级）。
        ratio = (s_io / n_io) if n_io >= 65536.0 else None
        scored.append((s_io, n_io, ratio, s_cpu, n_cpu, pid, names.get(pid, "?")))
    scored.sort(key=lambda x: -x[0])

    emit("  %-26s %12s %12s %9s %9s %9s" % ("进程", "卡顿期IO", "正常期IO", "卡顿CPU%", "正常CPU%", "IO倍率"))
    for s_io, n_io, ratio, s_cpu, n_cpu, pid, name in scored[:args.top]:
        flag = "  <-- 嫌疑" if (ratio is not None and ratio >= 3.0 and s_io > 1048576) else ""
        emit("  %-26s %12s %12s %8.1f%% %8.1f%% %9s%s" %
             (name, fmt_bps(s_io), fmt_bps(n_io), s_cpu, n_cpu, fmt_ratio(ratio), flag))
    if not proc_rows:
        emit("  (无 process_metrics.csv 数据)")

    # ---------- 卡顿期间文件IO热点 ----------
    if hotspot_rows:
        emit("")
        emit("## 卡顿期间文件IO热点（按读写总量）")
        file_totals = defaultdict(lambda: [0, ""])
        for r in hotspot_rows:
            ms = fnum(r.get("elapsed_ms", 0))
            if not any(ms - args.hotspot_interval <= w[1] and ms >= w[0] for w in windows):
                continue
            bs = fnum(r.get("read_bytes", 0)) + fnum(r.get("write_bytes", 0))
            key = (r.get("pid", ""), r.get("file_path", ""))
            f = file_totals[key]
            f[0] += bs; f[1] = r.get("process_name", "")
        ranked = sorted(file_totals.items(), key=lambda kv: -kv[1][0])[:args.top]
        for (pid, fpath), (bs, name) in ranked:
            emit("  %-24s %10s   %s" % (name, fmt_mb(bs), fpath))

    # ---------- 磁盘队列 / 温度 / CPU频率 对比 ----------
    if sys_rows and disk_cols:
        emit("")
        emit("## 磁盘队列长度（卡顿期峰值 vs 正常期峰值）")
        st_peak = {c: 0.0 for c in disk_cols}
        no_peak = {c: 0.0 for c in disk_cols}
        for r in sys_rows:
            t = fnum(r.get("elapsed_ms", 0))
            for c in disk_cols:
                v = fnum(r.get(c, 0))
                if in_any_window(t, windows, args.window_margin):
                    st_peak[c] = max(st_peak[c], v)
                else:
                    no_peak[c] = max(no_peak[c], v)
        emit("  %-20s %10s %10s" % ("计数器", "卡顿期峰值", "正常期峰值"))
        for c in disk_cols:
            emit("  %-20s %10.2f %10.2f" % (c, st_peak[c], no_peak[c]))

    if thermal_rows:
        emit("")
        emit("## 散热/频率（卡顿期 vs 正常期）")
        w_thermal = [r for r in thermal_rows
                     if in_any_window(fnum(r.get("elapsed_ms", 0)), windows, args.thermal_margin)]
        n_thermal = [r for r in thermal_rows
                     if not in_any_window(fnum(r.get("elapsed_ms", 0)), windows, args.thermal_margin)]
        base_perf = avg_positive(n_thermal, "cpu_perf_pct", min_valid=1.0)
        if base_perf:
            emit("  cpu_perf_pct  卡顿期最低: %.0f%%  正常期均值: %.0f%%  (差值 %.0f)" %
                 (col_min_positive(w_thermal, "cpu_perf_pct"), base_perf,
                  base_perf - col_min_positive(w_thermal, "cpu_perf_pct")))
        if col_max(w_thermal, "cpu_temp_c") > 0 or col_max(n_thermal, "cpu_temp_c") > 0:
            emit("  cpu_temp_c    卡顿期峰值: %.0f°C  正常期峰值: %.0f°C" %
                 (col_max(w_thermal, "cpu_temp_c"), col_max(n_thermal, "cpu_temp_c")))
        if col_max(w_thermal, "gpu_temp_c") > 0:
            emit("  gpu_temp_c    卡顿期峰值: %.0f°C" % col_max(w_thermal, "gpu_temp_c"))
        if col_max(w_thermal, "gpu_clock_mhz") > 0:
            emit("  gpu_clock_mhz 卡顿期最低: %.0fMHz" % col_min_positive(w_thermal, "gpu_clock_mhz"))

    emit("")
    emit("=" * 72)
    _write(d, lines)

def _write(d, lines):
    text = "\n".join(lines) + "\n"
    report_path = os.path.join(d, "analysis_report.txt")
    try:
        with open(report_path, "w", encoding="utf-8") as f:
            f.write(text)
    except Exception as e:
        print("[warn] 写入报告失败: %s" % e, file=sys.stderr)
        print(text)
        return
    print(text)
    print("报告已保存到 %s" % report_path)

if __name__ == "__main__":
    main()
