#!/usr/bin/env python3
"""Live UDP telemetry receiver & A/B performance analyzer for psx3ds."""

import argparse
import json
import math
import os
import signal
import socket
import sys
import time
from typing import Any, Dict, List, Optional


def percentile(sorted_vals: List[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    pos = (pct / 100.0) * (len(sorted_vals) - 1)
    lo = int(math.floor(pos))
    hi = min(lo + 1, len(sorted_vals) - 1)
    frac = pos - lo
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac


def summarize_stats(vals: List[float]) -> Dict[str, float]:
    if not vals:
        return {"mean": 0.0, "p50": 0.0, "p90": 0.0, "p99": 0.0, "min": 0.0, "max": 0.0}
    s = sorted(vals)
    return {
        "mean": sum(s) / len(s),
        "p50": percentile(s, 50.0),
        "p90": percentile(s, 90.0),
        "p99": percentile(s, 99.0),
        "min": s[0],
        "max": s[-1],
    }


def load_perf_records(path: str) -> List[Dict[str, Any]]:
    records: List[Dict[str, Any]] = []
    with open(path, "r", encoding="utf-8") as fp:
        for line in fp:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if obj.get("type") == "perf":
                records.append(obj)
    return records


def agg_perf(records: List[Dict[str, Any]]) -> Dict[str, Any]:
    if not records:
        return {}

    def series_ms(key: str) -> Dict[str, float]:
        return summarize_stats([float(r.get(key, 0.0)) / 1000.0 for r in records])

    def series_raw(key: str) -> Dict[str, float]:
        return summarize_stats([float(r.get(key, 0.0)) for r in records])

    def per_frame_mean(key: str) -> float:
        tot_n = sum(max(1, int(r.get("n", 1))) for r in records)
        tot_v = sum(float(r.get(key, 0.0)) for r in records)
        return tot_v / tot_n if tot_n else 0.0

    def total_sum(key: str) -> int:
        return sum(int(r.get(key, 0)) for r in records)

    tot_frames = sum(int(r.get("n", 0)) for r in records)
    tot_wall_ms = sum(float(r.get("wall_ms", 0.0)) for r in records)
    tex_up = total_sum("tex_up")
    tex_hit = total_sum("tex_hit")
    tex_tot = tex_up + tex_hit

    c2_ms_per_sec = (
        (total_sum("c2_us") / 1000.0) / (tot_wall_ms / 1000.0)
        if tot_wall_ms > 0.0
        else 0.0
    )

    return {
        "windows": len(records),
        "frames": tot_frames,
        "wall_s": tot_wall_ms / 1000.0,
        "fps": series_raw("fps"),
        "raw_fps": series_raw("raw_fps"),
        "f_avg_ms": series_ms("f_avg"),
        "f_max_ms": series_ms("f_max"),
        "p_avg_ms": series_ms("p_avg"),
        "p_max_ms": series_ms("p_max"),
        "slp_ms": series_ms("slp"),
        "cpu_ms": series_ms("cpu"),
        "evt_ms": series_ms("evt"),
        "jit_c_ms": series_ms("jit_c"),
        "g_dma_ms": series_ms("g_dma"),
        "g_beg_ms": series_ms("g_beg"),
        "g_tex_ms": series_ms("g_tex"),
        "g_sub_ms": series_ms("g_sub"),
        "g_pre_ms": series_ms("g_pre"),
        "aud_p_ms": series_ms("aud_p"),
        "aud_s_ms": series_ms("aud_s"),
        "ui_ms": series_ms("ui"),
        "ibtc_pct": series_raw("ibtc_pct")["mean"],
        "srd_pf": per_frame_mean("srd"),
        "swr_pf": per_frame_mean("swr"),
        "smc_tot": total_sum("smc"),
        "blk_c_pf": per_frame_mean("blk_c"),
        "gte_in_pf": per_frame_mean("gte_in"),
        "gte_hlp_pf": per_frame_mean("gte_hlp"),
        "idle_pf": per_frame_mean("idle"),
        "prims_pf": per_frame_mean("prims"),
        "batches_pf": per_frame_mean("batches"),
        "brk_slot_pf": per_frame_mean("brk_slot"),
        "brk_alp_pf": per_frame_mean("brk_alp"),
        "brk_abr_pf": per_frame_mean("brk_abr"),
        "brk_sci_pf": per_frame_mean("brk_sci"),
        "tex_up_pf": per_frame_mean("tex_up"),
        "tex_hit_pf": per_frame_mean("tex_hit"),
        "tex_hit_pct": (100.0 * tex_hit / tex_tot) if tex_tot > 0 else 0.0,
        "g_stalls_tot": total_sum("g_stalls"),
        "rdback_tot": total_sum("rdback"),
        "wb_act": series_raw("wb_act"),
        "aud_q": series_raw("aud_q"),
        "spu_out": series_raw("spu_out"),
        "spu_cmd": series_raw("spu_cmd"),
        "xa_q": series_raw("xa_q"),
        "und_tot": total_sum("und"),
        "rearm_tot": total_sum("rearm"),
        "s_drn_tot": total_sum("s_drn"),
        "c2_ms_per_s": c2_ms_per_sec,
    }


def print_summary(path: str, compare_path: Optional[str] = None) -> int:
    recs = load_perf_records(path)
    if not recs:
        print(f"No 'perf' telemetry records found in {path}", file=sys.stderr)
        return 1
    cur = agg_perf(recs)

    base = None
    if compare_path:
        base_recs = load_perf_records(compare_path)
        if not base_recs:
            print(f"No 'perf' telemetry records found in baseline {compare_path}", file=sys.stderr)
            return 1
        base = agg_perf(base_recs)

    print(
        f"=== Telemetry Summary: {path} ({cur['windows']} windows, "
        f"{cur['frames']} frames, {cur['wall_s']:.1f}s) ==="
    )
    if base:
        print(
            f"=== Baseline Compare : {compare_path} ({base['windows']} windows, "
            f"{base['frames']} frames, {base['wall_s']:.1f}s) ==="
        )

    def fmt_dist(label: str, key: str, unit: str = "ms", higher_better: bool = False) -> None:
        d = cur[key]
        line = (
            f"  {label:<16s} mean={d['mean']:7.2f}{unit}  "
            f"p50={d['p50']:7.2f}  p90={d['p90']:7.2f}  p99={d['p99']:7.2f}  max={d['max']:7.2f}"
        )
        if base:
            bd = base[key]
            diff = d["mean"] - bd["mean"]
            pct = (100.0 * diff / bd["mean"]) if abs(bd["mean"]) > 1e-9 else 0.0
            tag = ""
            if abs(pct) >= 0.5:
                good = (diff > 0) if higher_better else (diff < 0)
                tag = " [BETTER]" if good else " [WORSE]"
            line += f"  | base={bd['mean']:7.2f}  delta={diff:+7.2f} ({pct:+5.1f}%){tag}"
        print(line)

    def fmt_scalar(label: str, key: str, unit: str = "", fmt: str = ".2f") -> None:
        val = cur[key]
        line = f"  {label:<18s} {format(val, fmt)}{unit}"
        if base:
            bval = base[key]
            diff = val - bval
            pct = (100.0 * diff / bval) if abs(bval) > 1e-9 else 0.0
            line += f"  | base={format(bval, fmt)}{unit}  delta={diff:+{fmt}} ({pct:+5.1f}%)"
        print(line)

    print("\n[Framerate & Frame Time]")
    fmt_dist("FPS (wall)", "fps", unit="", higher_better=True)
    fmt_dist("FPS (uncapped)", "raw_fps", unit="", higher_better=True)
    fmt_dist("Frame work", "f_avg_ms")
    fmt_dist("Frame max", "f_max_ms")
    fmt_dist("Paced wall", "p_avg_ms")
    fmt_dist("Pacer sleep", "slp_ms")

    print("\n[Per-Frame Time Breakdown (ms/frame)]")
    fmt_dist("CPU (JIT/int)", "cpu_ms")
    fmt_dist("Events (sched)", "evt_ms")
    fmt_dist("GPU DMA write", "g_dma_ms")
    fmt_dist("GPU FrameBegin", "g_beg_ms")
    fmt_dist("GPU TexUpload", "g_tex_ms")
    fmt_dist("GPU Submit", "g_sub_ms")
    fmt_dist("GPU Present", "g_pre_ms")
    fmt_dist("JIT Compile", "jit_c_ms")
    fmt_dist("Audio Pump C0", "aud_p_ms")
    fmt_dist("Audio Sync C0", "aud_s_ms")
    fmt_dist("Bottom UI", "ui_ms")

    print("\n[GPU Batches & Texture Cache (per frame unless noted)]")
    fmt_scalar("Primitives/f", "prims_pf")
    fmt_scalar("Batches/f", "batches_pf")
    fmt_scalar("Brk slot/f", "brk_slot_pf")
    fmt_scalar("Brk alpha/f", "brk_alp_pf")
    fmt_scalar("Brk abr/f", "brk_abr_pf")
    fmt_scalar("Brk scissor/f", "brk_sci_pf")
    fmt_scalar("Tex uploads/f", "tex_up_pf")
    fmt_scalar("Tex hits/f", "tex_hit_pf")
    fmt_scalar("Tex hit %", "tex_hit_pct", unit="%")
    fmt_scalar("GPU stalls total", "g_stalls_tot", fmt="d")
    fmt_scalar("Readbacks total", "rdback_tot", fmt="d")

    print("\n[CPU / JIT / GTE (per frame unless noted)]")
    fmt_scalar("IBTC hit %", "ibtc_pct", unit="%")
    fmt_scalar("Slow reads/f", "srd_pf")
    fmt_scalar("Slow writes/f", "swr_pf")
    fmt_scalar("SMC inval total", "smc_tot", fmt="d")
    fmt_scalar("Blocks comp/f", "blk_c_pf")
    fmt_scalar("GTE inline/f", "gte_in_pf")
    fmt_scalar("GTE helper/f", "gte_hlp_pf")
    fmt_scalar("Idle skips/f", "idle_pf")

    print("\n[Audio / NDSP / SPU Worker]")
    fmt_dist("NDSP wb active", "wb_act", unit="")
    fmt_dist("Total queued", "aud_q", unit="f")
    fmt_dist("SPU out_ring", "spu_out", unit="f")
    fmt_dist("SPU cmd backlog", "spu_cmd", unit="c")
    fmt_dist("XA ring queued", "xa_q", unit="f")
    fmt_scalar("Underruns total", "und_tot", fmt="d")
    fmt_scalar("Rearms total", "rearm_tot", fmt="d")
    fmt_scalar("Sync drains tot", "s_drn_tot", fmt="d")
    fmt_scalar("Worker render", "c2_ms_per_s", unit=" ms/s")
    return 0


def format_perf_line(obj: Dict[str, Any]) -> str:
    seq = int(obj.get("seq", 0))
    t_s = float(obj.get("t_ms", 0)) / 1000.0
    n = max(1, int(obj.get("n", 1)))
    fps = float(obj.get("fps", 0.0))
    raw_fps = float(obj.get("raw_fps", 0.0))
    f_avg = float(obj.get("f_avg", 0)) / 1000.0
    f_max = float(obj.get("f_max", 0)) / 1000.0
    cpu = float(obj.get("cpu", 0)) / 1000.0
    evt = float(obj.get("evt", 0)) / 1000.0
    g_dma = float(obj.get("g_dma", 0)) / 1000.0
    g_beg = float(obj.get("g_beg", 0)) / 1000.0
    g_tex = float(obj.get("g_tex", 0)) / 1000.0
    g_sub = float(obj.get("g_sub", 0)) / 1000.0
    g_pre = float(obj.get("g_pre", 0)) / 1000.0
    aud_p = float(obj.get("aud_p", 0)) / 1000.0
    aud_s = float(obj.get("aud_s", 0)) / 1000.0
    ui = float(obj.get("ui", 0)) / 1000.0

    prims_pf = float(obj.get("prims", 0)) / n
    batches_pf = float(obj.get("batches", 0)) / n
    tex_up_pf = float(obj.get("tex_up", 0)) / n
    tex_hit_pf = float(obj.get("tex_hit", 0)) / n

    wb_act = int(obj.get("wb_act", 0))
    aud_q = int(obj.get("aud_q", 0))
    spu_out = int(obj.get("spu_out", 0))
    spu_cmd = int(obj.get("spu_cmd", 0))
    xa_q = int(obj.get("xa_q", 0))
    und = int(obj.get("und", 0))
    rearm = int(obj.get("rearm", 0))
    c2_ms = float(obj.get("c2_us", 0)) / 1000.0

    return (
        f"[#{seq:04d} {t_s:6.1f}s] fps={fps:5.1f}(raw={raw_fps:5.1f}) "
        f"f={f_avg:4.1f}/{f_max:4.1f}ms "
        f"cpu={cpu:4.1f} evt={evt:4.1f} dma={g_dma:4.1f} "
        f"beg={g_beg:4.1f} tex={g_tex:4.1f} sub={g_sub:4.1f} pre={g_pre:4.1f} "
        f"aud={aud_p:4.1f}(s={aud_s:3.1f}) ui={ui:3.1f} | "
        f"p={prims_pf:4.0f} b={batches_pf:3.0f} t={tex_up_pf:3.1f}/{tex_hit_pf:4.0f} | "
        f"wb={wb_act} q={aud_q} out={spu_out} cmd={spu_cmd} xa={xa_q} "
        f"und={und} re={rearm} c2={c2_ms:4.1f}ms"
    )


def run_listener(bind_ip: str, port: int, out_path: Optional[str]) -> int:
    out_fp = None
    if out_path:
        parent = os.path.dirname(os.path.abspath(out_path))
        if parent:
            os.makedirs(parent, exist_ok=True)
        out_fp = open(out_path, "a", encoding="utf-8", buffering=1)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((bind_ip, port))
    sock.settimeout(1.0)

    running = True

    def handle_sig(_signum: int, _frame: Any) -> None:
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    print(
        f"[telemetry_recv] Listening UDP on {bind_ip}:{port}"
        + (f" -> {out_path}" if out_path else ""),
        flush=True,
    )

    try:
        while running:
            try:
                data, addr = sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break

            text = data.decode("utf-8", errors="replace")
            for raw_line in text.splitlines():
                raw_line = raw_line.strip()
                if not raw_line:
                    continue
                try:
                    obj = json.loads(raw_line)
                except json.JSONDecodeError:
                    print(f"[RAW {addr[0]}] {raw_line}", flush=True)
                    continue

                obj["host_ts"] = round(time.time(), 4)
                if out_fp:
                    out_fp.write(json.dumps(obj, separators=(",", ":")) + "\n")
                    out_fp.flush()

                kind = obj.get("type", "")
                if kind == "perf":
                    print(format_perf_line(obj), flush=True)
                elif kind == "srd":
                    t_s = float(obj.get("t_ms", 0)) / 1000.0
                    ovf = int(obj.get("ovf", 0))
                    items = []
                    for entry in obj.get("top", []):
                        if isinstance(entry, list) and len(entry) >= 4:
                            key, saddr, spc, cnt = entry[0], entry[1], entry[2], entry[3]
                            if key == saddr:
                                items.append(f"{key}(pc={spc})={cnt}")
                            else:
                                items.append(f"{key}(ex={saddr} pc={spc})={cnt}")
                    print(f"[SRD  {t_s:6.1f}s] ovf={ovf} " + " ".join(items), flush=True)
                elif kind == "log":
                    t_s = float(obj.get("t_ms", 0)) / 1000.0
                    print(f"[LOG  {t_s:6.1f}s] {obj.get('msg', '')}", flush=True)
                elif kind == "boot":
                    t_s = float(obj.get("t_ms", 0)) / 1000.0
                    print(
                        f"[BOOT {t_s:6.1f}s] game={obj.get('game')} cpu={obj.get('cpu')} "
                        f"gpu={obj.get('gpu')} spu_core={obj.get('spu_core')} "
                        f"cd_core={obj.get('cd_core')} async={obj.get('spu_async')} "
                        f"reverb={obj.get('reverb')} pal={obj.get('pal')}",
                        flush=True,
                    )
                elif kind == "hello":
                    print(
                        f"[HELLO {addr[0]}:{addr[1]}] ver={obj.get('ver')} "
                        f"n3ds={obj.get('n3ds')} mhz={obj.get('mhz')} "
                        f"interval={obj.get('interval')} logs={obj.get('logs')}",
                        flush=True,
                    )
                else:
                    print(f"[{kind or 'PKT'}] {obj}", flush=True)
    finally:
        sock.close()
        if out_fp:
            out_fp.close()

    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="psx3ds live UDP telemetry receiver & analyzer")
    parser.add_argument("--bind", default="0.0.0.0", help="UDP bind IP (default 0.0.0.0)")
    parser.add_argument("--port", type=int, default=9333, help="UDP port (default 9333)")
    parser.add_argument("--out", help="Output JSONL file path (append mode)")
    parser.add_argument("--summary", help="Summarize an existing JSONL telemetry log")
    parser.add_argument("--compare", help="Optional baseline JSONL to compare against --summary")
    args = parser.parse_args()

    if args.summary:
        return print_summary(args.summary, args.compare)
    return run_listener(args.bind, args.port, args.out)


if __name__ == "__main__":
    raise SystemExit(main())
