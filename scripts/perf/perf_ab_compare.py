#!/usr/bin/env python3
"""Compare 60-second A/B performance captures between baseline and candidate Prism builds.

Supported inputs per capture directory:
  - telemetry.csv           (produced by scripts/perf/perf_ab_capture.ps1)
  - performance_window.slp  (viewer --logperformance LLSD XML FastTimer stream)
  - presentmon.csv          (optional PresentMon CSV for exact MsBetweenPresents / MsGPUActive)
  - tracy.csv               (optional tracy-csvexport CSV for per-zone CPU/GPU timings)
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import re
import statistics
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Dict, List, Optional, Tuple


KEY_FAST_TIMERS = [
    "Total",
    "Frame",
    "Render Geometry",
    "Deferred Shading",
    "Alpha Objects",
    "Render Materials",
    "Avatars",
    "Swap",
    "Sort Draw State",
    "Geo Update",
    "Pipeline",
    "Pools (Deferred)",
    "Pools (Post)",
]

KEY_TRACY_ZONES = [
    "fullscreen lights",
    "local lights",
    "renderDeferredLighting",
    "renderDeferredLighting - fullscreen lights",
    "renderGeomPostDeferred",
    "LLDrawPoolAlpha::renderAlpha",
    "LLPipeline::bindDeferredShaderAlphaPass",
    "LLPipeline::bindReflectionProbes",
    "LLVertexBuffer::bindMegaArenaForDraw",
    "LLGLSLShader::uniform",
]


def percentile(values: List[float], pct: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    idx = (len(s) - 1) * (pct / 100.0)
    lo = int(math.floor(idx))
    hi = min(lo + 1, len(s) - 1)
    frac = idx - lo
    return s[lo] * (1.0 - frac) + s[hi] * frac


def summarize(values: List[float]) -> Dict[str, float]:
    if not values:
        return {"n": 0, "mean": 0.0, "p50": 0.0, "p95": 0.0, "p99": 0.0, "max": 0.0}
    return {
        "n": float(len(values)),
        "mean": statistics.fmean(values),
        "p50": percentile(values, 50.0),
        "p95": percentile(values, 95.0),
        "p99": percentile(values, 99.0),
        "max": max(values),
    }


def parse_float(val: str) -> Optional[float]:
    if val is None:
        return None
    val = val.strip()
    if not val or val.upper() in ("N/A", "NA", "NAN"):
        return None
    try:
        return float(val)
    except ValueError:
        return None


def load_telemetry_csv(path: Path) -> Dict[str, Dict[str, float]]:
    if not path.is_file():
        return {}
    cols: Dict[str, List[float]] = {
        "ram_ws_mb": [],
        "ram_peak_ws_mb": [],
        "ram_private_mb": [],
        "vram_dedicated_mb": [],
        "vram_shared_mb": [],
        "gpu_3d_util_pct": [],
        "nvidia_gpu_util_pct": [],
        "nvidia_vram_used_mb": [],
        "nvidia_clock_mhz": [],
        "nvidia_power_w": [],
    }
    elapsed: List[float] = []
    cpu_tot: List[float] = []

    with path.open("r", encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            e = parse_float(row.get("elapsed_s", ""))
            c = parse_float(row.get("cpu_total_s", ""))
            if e is not None and c is not None:
                elapsed.append(e)
                cpu_tot.append(c)
            for k in cols:
                v = parse_float(row.get(k, ""))
                if v is not None:
                    cols[k].append(v)

    out = {k: summarize(v) for k, v in cols.items() if v}
    if len(elapsed) >= 2 and elapsed[-1] > elapsed[0]:
        cpu_cores_avg = (cpu_tot[-1] - cpu_tot[0]) / (elapsed[-1] - elapsed[0])
        out["cpu_busy_cores"] = {
            "n": float(len(elapsed)),
            "mean": cpu_cores_avg,
            "p50": cpu_cores_avg,
            "p95": cpu_cores_avg,
            "p99": cpu_cores_avg,
            "max": cpu_cores_avg,
        }
    return out


def parse_slp_frames(path: Path) -> Dict[str, List[float]]:
    """Parse concatenated LLSD XML frames from performance_window.slp into ms lists per timer."""
    if not path.is_file():
        return {}
    raw = path.read_text(encoding="utf-8", errors="ignore")
    blocks = re.findall(r"<llsd>.*?</llsd>", raw, flags=re.DOTALL)
    timers_ms: Dict[str, List[float]] = {}

    for block in blocks:
        try:
            root = ET.fromstring(block)
        except ET.ParseError:
            continue
        top_map = root.find("map")
        if top_map is None:
            continue
        elems = list(top_map)
        for i in range(0, len(elems) - 1, 2):
            if elems[i].tag != "key" or elems[i + 1].tag != "map":
                continue
            timer_name = elems[i].text or ""
            sub = list(elems[i + 1])
            for j in range(0, len(sub) - 1, 2):
                if sub[j].tag == "key" and sub[j].text == "Time":
                    val = parse_float(sub[j + 1].text or "")
                    if val is not None and val >= 0.0:
                        timers_ms.setdefault(timer_name, []).append(val * 1000.0)
                    break

    return timers_ms


def load_presentmon_csv(path: Path) -> Dict[str, Dict[str, float]]:
    if not path.is_file():
        return {}
    frame_ms: List[float] = []
    gpu_ms: List[float] = []
    cpu_ms: List[float] = []
    with path.open("r", encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            ft = parse_float(row.get("MsBetweenPresents", "") or row.get("FrameTime", ""))
            if ft is not None and ft > 0.0:
                frame_ms.append(ft)
            gt = parse_float(row.get("MsGPUActive", "") or row.get("GPUTime", ""))
            if gt is not None and gt >= 0.0:
                gpu_ms.append(gt)
            ct = parse_float(row.get("MsCPUBusy", "") or row.get("CPUBusy", ""))
            if ct is not None and ct >= 0.0:
                cpu_ms.append(ct)
    out: Dict[str, Dict[str, float]] = {}
    if frame_ms:
        out["frame_time_ms"] = summarize(frame_ms)
        out["fps"] = summarize([1000.0 / x for x in frame_ms if x > 0.0])
    if gpu_ms:
        out["gpu_time_ms"] = summarize(gpu_ms)
    if cpu_ms:
        out["cpu_busy_ms"] = summarize(cpu_ms)
    return out


def load_tracy_csv(path: Path) -> Dict[str, Dict[str, float]]:
    """Parse tracy-csvexport output (columns: name, src_file, src_line, total_ns, total_perc, counts, mean_ns, min_ns, max_ns, std_ns)."""
    if not path.is_file():
        return {}
    zones: Dict[str, Dict[str, float]] = {}
    with path.open("r", encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            name = (row.get("name") or "").strip()
            if not name:
                continue
            mean_ns = parse_float(row.get("mean_ns", ""))
            max_ns = parse_float(row.get("max_ns", ""))
            total_ns = parse_float(row.get("total_ns", ""))
            counts = parse_float(row.get("counts", "")) or 0.0
            if mean_ns is None:
                continue
            zones[name] = {
                "mean_ms": mean_ns / 1e6,
                "max_ms": (max_ns or 0.0) / 1e6,
                "total_ms": (total_ns or 0.0) / 1e6,
                "counts": counts,
            }
    return zones


def load_capture(
    capture_dir: Path,
    presentmon_override: Optional[Path] = None,
    tracy_override: Optional[Path] = None,
) -> Dict[str, object]:
    meta_path = capture_dir / "meta.json"
    meta = json.loads(meta_path.read_text(encoding="utf-8")) if meta_path.is_file() else {}
    telemetry = load_telemetry_csv(capture_dir / "telemetry.csv")

    slp_path = capture_dir / "performance_window.slp"
    if not slp_path.is_file() and (capture_dir / "performance.slp").is_file():
        slp_path = capture_dir / "performance.slp"
    slp_raw = parse_slp_frames(slp_path)
    slp_summary = {k: summarize(v) for k, v in slp_raw.items() if v}

    pm_path = presentmon_override or (capture_dir / "presentmon.csv")
    presentmon = load_presentmon_csv(pm_path)

    tr_path = tracy_override or (capture_dir / "tracy.csv")
    tracy = load_tracy_csv(tr_path)

    return {
        "dir": str(capture_dir),
        "meta": meta,
        "telemetry": telemetry,
        "slp": slp_summary,
        "presentmon": presentmon,
        "tracy": tracy,
    }


def fmt_delta(base: float, cand: float, lower_is_better: bool = True, warn_pct: float = 5.0) -> Tuple[str, str]:
    if base == 0.0:
        return ("n/a", "OK")
    pct = ((cand - base) / abs(base)) * 100.0
    sign = "+" if pct >= 0 else ""
    delta_str = f"{sign}{pct:.2f}%"
    regressed = (pct > warn_pct) if lower_is_better else (pct < -warn_pct)
    improved = (pct < -warn_pct) if lower_is_better else (pct > warn_pct)
    status = "REGRESSION" if regressed else ("IMPROVED" if improved else "PARITY")
    return delta_str, status


def build_report(base: Dict[str, object], cand: Dict[str, object]) -> Tuple[str, int]:
    lines: List[str] = []
    regressions = 0

    b_meta = base["meta"]
    c_meta = cand["meta"]
    lines.append("# Prism Performance A/B Comparison")
    lines.append("")
    lines.append(f"- **Baseline**: `{base['dir']}` (`{b_meta.get('exe_path', 'n/a')}`)")
    lines.append(f"- **Candidate**: `{cand['dir']}` (`{c_meta.get('exe_path', 'n/a')}`)")
    lines.append(f"- **Scenario**: `{c_meta.get('scenario') or b_meta.get('scenario') or 'unspecified'}`")
    lines.append("")

    def add_table(title: str, rows: List[Tuple[str, float, float, str, bool, float]]) -> None:
        nonlocal regressions
        if not rows:
            return
        lines.append(f"## {title}")
        lines.append("")
        lines.append("| Metric | Baseline | Candidate | Delta | Status |")
        lines.append("| :--- | ---: | ---: | ---: | :--- |")
        for name, bv, cv, unit, lower_better, thresh in rows:
            d_str, status = fmt_delta(bv, cv, lower_is_better=lower_better, warn_pct=thresh)
            if status == "REGRESSION":
                regressions += 1
            lines.append(f"| {name} | {bv:.2f} {unit} | {cv:.2f} {unit} | {d_str} | {status} |")
        lines.append("")

    # 1. PresentMon frame & GPU time (if supplied)
    b_pm = base["presentmon"]
    c_pm = cand["presentmon"]
    pm_rows = []
    if "frame_time_ms" in b_pm and "frame_time_ms" in c_pm:
        pm_rows.append(("Frame Time (mean)", b_pm["frame_time_ms"]["mean"], c_pm["frame_time_ms"]["mean"], "ms", True, 5.0))
        pm_rows.append(("Frame Time (p95)", b_pm["frame_time_ms"]["p95"], c_pm["frame_time_ms"]["p95"], "ms", True, 5.0))
        pm_rows.append(("Frame Time (p99)", b_pm["frame_time_ms"]["p99"], c_pm["frame_time_ms"]["p99"], "ms", True, 5.0))
        pm_rows.append(("FPS (mean)", b_pm["fps"]["mean"], c_pm["fps"]["mean"], "FPS", False, 5.0))
    if "gpu_time_ms" in b_pm and "gpu_time_ms" in c_pm:
        pm_rows.append(("GPU Time (mean)", b_pm["gpu_time_ms"]["mean"], c_pm["gpu_time_ms"]["mean"], "ms", True, 5.0))
        pm_rows.append(("GPU Time (p95)", b_pm["gpu_time_ms"]["p95"], c_pm["gpu_time_ms"]["p95"], "ms", True, 5.0))
    if "cpu_busy_ms" in b_pm and "cpu_busy_ms" in c_pm:
        pm_rows.append(("CPU Busy (mean)", b_pm["cpu_busy_ms"]["mean"], c_pm["cpu_busy_ms"]["mean"], "ms", True, 5.0))
    add_table("Frame & GPU Timing (PresentMon)", pm_rows)

    # 2. Telemetry CSV (VRAM, RAM, GPU 3D util, CPU)
    b_tel = base["telemetry"]
    c_tel = cand["telemetry"]
    tel_rows = []
    tel_specs = [
        ("Dedicated VRAM (peak)", "vram_dedicated_mb", "max", "MB", True, 10.0),
        ("Dedicated VRAM (mean)", "vram_dedicated_mb", "mean", "MB", True, 10.0),
        ("Shared VRAM (peak)", "vram_shared_mb", "max", "MB", True, 10.0),
        ("Board VRAM nvidia-smi (peak)", "nvidia_vram_used_mb", "max", "MB", True, 10.0),
        ("Process RAM Working Set (peak)", "ram_peak_ws_mb", "max", "MB", True, 10.0),
        ("Process RAM Working Set (mean)", "ram_ws_mb", "mean", "MB", True, 10.0),
        ("Process Private RAM (peak)", "ram_private_mb", "max", "MB", True, 10.0),
        ("GPU 3D Engine Util (mean)", "gpu_3d_util_pct", "mean", "%", True, 8.0),
        ("NVIDIA GPU Util (mean)", "nvidia_gpu_util_pct", "mean", "%", True, 8.0),
        ("CPU Utilization (avg cores)", "cpu_busy_cores", "mean", "cores", True, 8.0),
    ]
    for label, key, stat, unit, lower_better, thresh in tel_specs:
        if key in b_tel and key in c_tel:
            tel_rows.append((label, b_tel[key][stat], c_tel[key][stat], unit, lower_better, thresh))
    add_table("VRAM, RAM & GPU Telemetry (60s Capture)", tel_rows)

    # 3. Built-in viewer FastTimers (--logperformance SLP)
    b_slp = base["slp"]
    c_slp = cand["slp"]
    slp_rows = []
    seen = set()
    ordered_timers = [t for t in KEY_FAST_TIMERS if t in b_slp and t in c_slp]
    for t in ordered_timers:
        seen.add(t)
        slp_rows.append((f"{t} (mean)", b_slp[t]["mean"], c_slp[t]["mean"], "ms", True, 5.0))
        if t in ("Total", "Frame", "Deferred Shading", "Alpha Objects"):
            slp_rows.append((f"{t} (p95)", b_slp[t]["p95"], c_slp[t]["p95"], "ms", True, 5.0))
    # Also surface any timer whose mean differs by > 0.25 ms
    for t in sorted(set(b_slp.keys()) & set(c_slp.keys())):
        if t in seen:
            continue
        if abs(c_slp[t]["mean"] - b_slp[t]["mean"]) >= 0.25:
            slp_rows.append((f"{t} (mean)", b_slp[t]["mean"], c_slp[t]["mean"], "ms", True, 5.0))
    add_table("Viewer FastTimers (--logperformance)", slp_rows)

    # 4. Tracy per-zone breakdown (if supplied)
    b_tr = base["tracy"]
    c_tr = cand["tracy"]
    tr_rows = []
    if b_tr and c_tr:
        common = set(b_tr.keys()) & set(c_tr.keys())
        matched = []
        for pat in KEY_TRACY_ZONES:
            for z in sorted(common):
                if pat.lower() in z.lower() and z not in matched:
                    matched.append(z)
        for z in matched:
            tr_rows.append((f"{z} (mean/call)", b_tr[z]["mean_ms"], c_tr[z]["mean_ms"], "ms", True, 5.0))
            tr_rows.append((f"{z} (total)", b_tr[z]["total_ms"], c_tr[z]["total_ms"], "ms", True, 5.0))
    add_table("Tracy Targeted Zones", tr_rows)

    lines.append(f"**Summary**: {regressions} metric(s) exceeded regression threshold.")
    return "\n".join(lines) + "\n", regressions


def run_self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bdir = root / "baseline"
        cdir = root / "candidate"
        bdir.mkdir()
        cdir.mkdir()
        (bdir / "meta.json").write_text(json.dumps({"label": "baseline", "scenario": "selftest", "exe_path": "baseline.exe"}), encoding="utf-8")
        (cdir / "meta.json").write_text(json.dumps({"label": "candidate", "scenario": "selftest", "exe_path": "candidate.exe"}), encoding="utf-8")
        header = "elapsed_s,ram_ws_mb,ram_peak_ws_mb,ram_private_mb,vram_dedicated_mb,vram_shared_mb,gpu_3d_util_pct,nvidia_gpu_util_pct,nvidia_vram_used_mb,nvidia_clock_mhz,nvidia_power_w,cpu_total_s\n"
        (bdir / "telemetry.csv").write_text(header + "0.0,1500,1550,1400,2000,100,70,72,2400,2400,90,10.0\n1.0,1510,1550,1410,2050,100,71,73,2450,2400,91,11.5\n", encoding="utf-8")
        (cdir / "telemetry.csv").write_text(header + "0.0,1520,1560,1415,2040,102,70,71,2440,2400,90,10.0\n1.0,1525,1560,1420,2080,102,70,72,2470,2400,90,11.5\n", encoding="utf-8")
        slp_b = "<llsd><map><key>Total</key><map><key>Time</key><real>0.010</real><key>Calls</key><integer>1</integer></map><key>Alpha Objects</key><map><key>Time</key><real>0.002</real><key>Calls</key><integer>1</integer></map></map></llsd>\n"
        slp_c = "<llsd><map><key>Total</key><map><key>Time</key><real>0.0101</real><key>Calls</key><integer>1</integer></map><key>Alpha Objects</key><map><key>Time</key><real>0.00205</real><key>Calls</key><integer>1</integer></map></map></llsd>\n"
        (bdir / "performance_window.slp").write_text(slp_b * 10, encoding="utf-8")
        (cdir / "performance_window.slp").write_text(slp_c * 10, encoding="utf-8")
        report, regs = build_report(load_capture(bdir), load_capture(cdir))
        assert "Dedicated VRAM (peak)" in report
        assert "Total (mean)" in report
        assert regs == 0, f"Unexpected regression count: {regs}\n{report}"
        print("PERF_AB_COMPARE_SELF_TEST_OK")
        return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare Prism baseline vs candidate 60s performance captures.")
    ap.add_argument("baseline", nargs="?", help="Baseline capture directory")
    ap.add_argument("candidate", nargs="?", help="Candidate capture directory")
    ap.add_argument("--baseline-presentmon", type=Path, default=None)
    ap.add_argument("--candidate-presentmon", type=Path, default=None)
    ap.add_argument("--baseline-tracy", type=Path, default=None)
    ap.add_argument("--candidate-tracy", type=Path, default=None)
    ap.add_argument("--out", type=Path, default=None, help="Optional Markdown report output path")
    ap.add_argument("--self-test", action="store_true", help="Run built-in parser and comparator verification")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.baseline or not args.candidate:
        ap.error("Provide baseline and candidate capture directories, or pass --self-test.")

    b = load_capture(Path(args.baseline), args.baseline_presentmon, args.baseline_tracy)
    c = load_capture(Path(args.candidate), args.candidate_presentmon, args.candidate_tracy)
    report, regs = build_report(b, c)
    print(report)
    if args.out:
        args.out.write_text(report, encoding="utf-8")
    return 1 if regs > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
