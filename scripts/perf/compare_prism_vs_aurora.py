#!/usr/bin/env python3
"""Summarize Prism per-frame CSV (prism_frames.csv) and optional PresentMon CSV (e.g. Aurora Viewer).

Usage:
  python scripts/perf/compare_prism_vs_aurora.py path/to/prism_frames.csv [--prism-presentmon pm_prism.csv] [--aurora-presentmon pm_aurora.csv]
"""
from __future__ import annotations

import argparse
import csv
import math
import statistics
from pathlib import Path
from typing import Dict, List


def pct(vals: List[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = (len(s) - 1) * (p / 100.0)
    lo = int(math.floor(idx))
    hi = min(lo + 1, len(s) - 1)
    frac = idx - lo
    return s[lo] * (1.0 - frac) + s[hi] * frac


def fmt_stats(name: str, vals: List[float]) -> str:
    if not vals:
        return f"| {name} | 0 | - | - | - | - | - |"
    mean = statistics.fmean(vals)
    p50 = pct(vals, 50.0)
    p95 = pct(vals, 95.0)
    p99 = pct(vals, 99.0)
    p999 = pct(vals, 99.9)
    low1_fps = (1000.0 / p99) if p99 > 0 else 0.0
    return f"| {name} | {len(vals)} | {mean:.2f} ms | {p50:.2f} ms | {p95:.2f} ms | {p99:.2f} ms ({low1_fps:.1f} FPS) | {p999:.2f} ms |"


def load_prism_csv(path: Path) -> Dict[str, List[float]]:
    cols: Dict[str, List[float]] = {
        "cpu_frame_ms": [],
        "gpu_frame_ms": [],
        "gpu_preskin_ms": [],
        "gpu_prez_ms": [],
        "gpu_gbuf_ms": [],
        "gpu_ssao_sun_ms": [],
        "visible_avatars": [],
        "preskin_tasks": [],
        "vram_used_mb": [],
    }
    with path.open("r", encoding="utf-8-sig", newline="") as f:
        for row in csv.DictReader(f):
            for k in cols:
                raw = row.get(k, "").strip()
                if not raw:
                    continue
                try:
                    val = float(raw)
                except ValueError:
                    continue
                if k.startswith("gpu_") and val < 0.0:
                    continue
                cols[k].append(val)
    return cols


def load_presentmon_ms(path: Path) -> List[float]:
    vals: List[float] = []
    with path.open("r", encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            raw = row.get("MsBetweenPresents") or row.get("FrameTime") or ""
            raw = raw.strip()
            if not raw:
                continue
            try:
                v = float(raw)
            except ValueError:
                continue
            if v > 0.0:
                vals.append(v)
    return vals


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("prism_csv", type=Path)
    ap.add_argument("--prism-presentmon", type=Path, default=None)
    ap.add_argument("--aurora-presentmon", type=Path, default=None)
    args = ap.parse_args()

    cols = load_prism_csv(args.prism_csv)
    print(f"### Prism Frame Telemetry ({args.prism_csv})")
    print("| Metric | Samples | Mean | p50 | p95 | p99 (1% Low) | p99.9 |")
    print("| :--- | :---: | :---: | :---: | :---: | :---: | :---: |")
    for k in ("cpu_frame_ms", "gpu_frame_ms", "gpu_preskin_ms", "gpu_prez_ms", "gpu_gbuf_ms", "gpu_ssao_sun_ms"):
        print(fmt_stats(k, cols[k]))
    if cols["visible_avatars"]:
        print(
            f"\nAvg visible avatars: {statistics.fmean(cols['visible_avatars']):.1f} | "
            f"Avg pre-skin tasks/frame: {statistics.fmean(cols['preskin_tasks']):.1f} | "
            f"Peak VRAM tracked: {max(cols['vram_used_mb']):.0f} MB"
        )

    if args.prism_presentmon or args.aurora_presentmon:
        print("\n### PresentMon Head-to-Head")
        print("| Viewer | Samples | Mean | p50 | p95 | p99 (1% Low) | p99.9 |")
        print("| :--- | :---: | :---: | :---: | :---: | :---: | :---: |")
        if args.prism_presentmon:
            print(fmt_stats("Prism", load_presentmon_ms(args.prism_presentmon)))
        if args.aurora_presentmon:
            print(fmt_stats("Aurora", load_presentmon_ms(args.aurora_presentmon)))


if __name__ == "__main__":
    main()
