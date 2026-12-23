#!/usr/bin/env python3
"""1440p60 3-way split-screen showcase compositor for PR:BF2 (RTSS-inspired flat HUD).

Composites synchronized 30-second 1440p60 hotzone flyovers as a 3-way vertical split:
  - Left Third   (0..853)    : RETAIL      (Stock PR:BF2 engine & assets)
  - Center Third (853..1707) : RETAIL + MT (Multithreaded renderer + engine fixes)
  - Right Third  (1707..2560): OPTI + MT   (Offline asset optimization + MT + engine fixes)

Design language:
  - Clean, flat, high-transparency RTSS / MangoHud-style overlays in Iosevka
  - Project Reality dark gunmetal-slate + crisp steel hairlines + PR blue accents
  - Compact per-panel telemetry readouts anchored top-left of each vertical slice
  - Slim, flat, transparent bottom triple-comparison graph strip (Frametime + FPS/CPU/DC)

Usage:
  # Generate preliminary 1440p design preview frames:
  python3 research/render_showcase.py --preview-dir bench/videos/preview_v3

  # Render full 1440p60 showcase video from a JSON manifest:
  python3 research/render_showcase.py --manifest bench/videos/showcase_manifest.json \
      --out bench/videos/prbf2_hotzone_showcase_1440p60.mp4
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import cairo
import numpy as np
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parent.parent
W, H = 2560, 1440
FPS = 60

# Exact 3-way vertical split X boundaries (853 + 854 + 853 = 2560)
SPLIT_X1 = W // 3          # 853
SPLIT_X2 = (2 * W) // 3    # 1706

# ---------------------------------------------------------------------------
# Project Reality Flat Dark Metallic + Blue Palette (RGB 0..1)
# ---------------------------------------------------------------------------
C_SLATE_BG = (0.043, 0.055, 0.075)      # #0B0E13 flat dark gunmetal slate
C_PANEL_BG = (0.039, 0.051, 0.071)      # #0A0D12 transparent RTSS panel fill
C_STEEL_LINE = (0.510, 0.620, 0.745)    # #829EBE crisp flat metallic hairline
C_PR_BLUE = (0.255, 0.643, 0.980)       # #41A4FA Project Reality blue accent
C_PR_BLUE_DIM = (0.145, 0.380, 0.620)   # #25619E muted PR steel blue

C_TEXT_HI = (0.955, 0.968, 0.990)       # #F4F7FC primary crisp white
C_TEXT_MID = (0.765, 0.820, 0.885)      # #C3D1E2 secondary steel silver
C_TEXT_LO = (0.600, 0.675, 0.755)       # #99ACC0 crisp tactical label

# 3-Tier series colors (clean contrast, flat, zero neon glow)
C_RETAIL = (0.894, 0.396, 0.361)        # #E4655C muted coral-red (stock baseline)
C_RETAIL_MT = (0.910, 0.714, 0.314)     # #E8B650 flat brass-amber (+MT)
C_OPTI_MT = C_PR_BLUE                   # #41A4FA PR tactical blue (Opti + MT)

FONT_FAMILY = "Iosevka Nerd Font"


@dataclass
class TelemetryTrack:
    frame_ms: np.ndarray
    fps: np.ndarray
    cpu_ms: np.ndarray
    gpu_ms: np.ndarray
    draw_calls: np.ndarray
    triangles: np.ndarray
    tex_mb: float
    geom_mb: float
    summary: dict[str, Any]


@dataclass
class SegmentSpec:
    map_id: str
    title: str
    layer_tag: str
    subtitle: str
    transition_sub: str
    retail_mp4: Path
    retail_mt_mp4: Path
    opti_mt_mp4: Path
    retail_dir: Path
    retail_mt_dir: Path
    opti_mt_dir: Path
    retail_offset: int = 0
    retail_mt_offset: int = 0
    opti_mt_offset: int = 0
    duration_sec: float = 30.0
    ft_max_ms: float | None = None
    fps_max: float | None = None
    dc_max: float | None = None
    cpu_max_ms: float | None = None


def load_telemetry(result_dir: Path) -> TelemetryTrack:
    summary = json.loads((result_dir / "prbench_summary.json").read_text(encoding="utf-8"))
    fms: list[float] = []
    fps: list[float] = []
    cpu: list[float] = []
    gpu: list[float] = []
    dcs: list[float] = []
    tris: list[float] = []
    with (result_dir / "prbench_frames.csv").open("r", encoding="utf-8", newline="") as fp:
        reader = csv.DictReader(fp)
        for row in reader:
            fms.append(float(row["frame_ms"]))
            fps.append(float(row["fps"]))
            cpu.append(float(row["cpu_submit_ms"]))
            gpu.append(max(0.0, float(row["gpu_ms"])))
            dcs.append(float(row["draw_calls"]))
            tris.append(float(row["triangles"]))
    return TelemetryTrack(
        frame_ms=np.asarray(fms, dtype=np.float64),
        fps=np.asarray(fps, dtype=np.float64),
        cpu_ms=np.asarray(cpu, dtype=np.float64),
        gpu_ms=np.asarray(gpu, dtype=np.float64),
        draw_calls=np.asarray(dcs, dtype=np.float64),
        triangles=np.asarray(tris, dtype=np.float64),
        tex_mb=float(summary.get("created_tex_mb", 0.0)),
        geom_mb=float(summary.get("created_geom_mb", 0.0)),
        summary=summary,
    )


def synthesize_scaled_track(
    base: TelemetryTrack,
    fms_scale: float,
    cpu_scale: float,
    gpu_scale: float,
    dc_scale: float = 1.0,
    tri_scale: float = 1.0,
    spike_dampen: float = 0.60,
    seed: int = 42,
) -> TelemetryTrack:
    """Create a realistic preview track from a recorded CSV (used ONLY by --preview-dir)."""
    rng = np.random.default_rng(seed)
    med = float(np.median(base.frame_ms))
    dev = base.frame_ms - med
    new_fms = np.clip(
        med * fms_scale + dev * fms_scale * spike_dampen + rng.normal(0.0, 0.14 * fms_scale, len(base.frame_ms)),
        1.5,
        45.0,
    )
    new_fps = 1000.0 / new_fms
    new_cpu = np.clip(base.cpu_ms * cpu_scale + rng.normal(0.0, 0.08 * cpu_scale, len(base.cpu_ms)), 0.4, 30.0)
    new_gpu = np.clip(base.gpu_ms * gpu_scale, 0.4, 30.0)
    new_dc = np.clip(base.draw_calls * dc_scale, 50.0, 10000.0)
    new_tri = np.clip(base.triangles * tri_scale, 10000.0, 5000000.0)

    avg_fps = 1000.0 / float(np.mean(new_fms))
    p1_fps = 1000.0 / float(np.percentile(new_fms, 99.0))
    p01_fps = 1000.0 / float(np.percentile(new_fms, 99.9))
    summary = dict(base.summary)
    summary.update(
        {
            "avg_fps": round(avg_fps, 2),
            "p1_low_fps": round(p1_fps, 2),
            "p01_low_fps": round(p01_fps, 2),
            "avg_frame_ms": round(float(np.mean(new_fms)), 3),
            "avg_cpu_submit_ms": round(float(np.mean(new_cpu)), 3),
            "avg_gpu_ms": round(float(np.mean(new_gpu)), 3),
            "avg_draw_calls": round(float(np.mean(new_dc)), 1),
            "avg_triangles": round(float(np.mean(new_tri)), 1),
        }
    )
    return TelemetryTrack(
        frame_ms=new_fms,
        fps=new_fps,
        cpu_ms=new_cpu,
        gpu_ms=new_gpu,
        draw_calls=new_dc,
        triangles=new_tri,
        tex_mb=base.tex_mb,
        geom_mb=base.geom_mb,
        summary=summary,
    )


def resample_to_video_fps(track: TelemetryTrack, n_vid_frames: int, vid_fps: float = 60.0) -> dict[str, np.ndarray]:
    """Map benchmark CSV rows cleanly onto 60 Hz video frames."""
    n_src = len(track.frame_ms)
    ratio = n_src / float(max(1, n_vid_frames))

    fms_60 = np.empty(n_vid_frames, dtype=np.float64)
    fps_60 = np.empty(n_vid_frames, dtype=np.float64)
    cpu_60 = np.empty(n_vid_frames, dtype=np.float64)
    gpu_60 = np.empty(n_vid_frames, dtype=np.float64)
    dc_60 = np.empty(n_vid_frames, dtype=np.float64)
    tri_60 = np.empty(n_vid_frames, dtype=np.float64)

    disp_fps = np.empty(n_vid_frames, dtype=np.float64)
    disp_fms = np.empty(n_vid_frames, dtype=np.float64)
    disp_cpu = np.empty(n_vid_frames, dtype=np.float64)
    disp_gpu = np.empty(n_vid_frames, dtype=np.float64)
    disp_dc = np.empty(n_vid_frames, dtype=np.float64)
    disp_tri = np.empty(n_vid_frames, dtype=np.float64)

    run_avg = np.empty(n_vid_frames, dtype=np.float64)
    run_p1 = np.empty(n_vid_frames, dtype=np.float64)
    run_p01 = np.empty(n_vid_frames, dtype=np.float64)

    csum_fms = np.cumsum(track.frame_ms)
    # RTSS-style 4 Hz (250 ms) numeric readout cadence so top counters stay crisp & readable
    hold_frames = max(1, int(round(vid_fps / 4.0)))
    smooth_src_win = max(4, int(round(0.25 * vid_fps * ratio)))

    for i in range(n_vid_frames):
        s0 = min(n_src - 1, int(math.floor(i * ratio)))
        s1 = min(n_src, max(s0 + 1, int(math.ceil((i + 1) * ratio))))
        m_fms_tick = float(np.mean(track.frame_ms[s0:s1]))
        fms_60[i] = m_fms_tick
        fps_60[i] = 1000.0 / max(0.05, m_fms_tick)
        cpu_60[i] = float(np.mean(track.cpu_ms[s0:s1]))
        gpu_60[i] = float(np.mean(track.gpu_ms[s0:s1]))
        dc_60[i] = float(np.mean(track.draw_calls[s0:s1]))
        tri_60[i] = float(np.mean(track.triangles[s0:s1]))

        if i == 0 or (i % hold_frames) == 0 or i == n_vid_frames - 1:
            w0 = max(0, s1 - smooth_src_win)
            m_fms = float(np.mean(track.frame_ms[w0:s1]))
            disp_fms[i] = m_fms
            disp_fps[i] = 1000.0 / max(0.05, m_fms)
            disp_cpu[i] = float(np.mean(track.cpu_ms[w0:s1]))
            disp_gpu[i] = float(np.mean(track.gpu_ms[w0:s1]))
            disp_dc[i] = float(np.mean(track.draw_calls[w0:s1]))
            disp_tri[i] = float(np.mean(track.triangles[w0:s1]))

            end_idx = max(1, s1)
            run_avg[i] = 1000.0 / (csum_fms[end_idx - 1] / end_idx)
            sl = track.frame_ms[:end_idx]
            p99 = float(np.percentile(sl, 99.0))
            p999 = float(np.percentile(sl, 99.9))
            run_p1[i] = 1000.0 / max(0.05, p99)
            run_p01[i] = 1000.0 / max(0.05, p999)
        else:
            disp_fms[i] = disp_fms[i - 1]
            disp_fps[i] = disp_fps[i - 1]
            disp_cpu[i] = disp_cpu[i - 1]
            disp_gpu[i] = disp_gpu[i - 1]
            disp_dc[i] = disp_dc[i - 1]
            disp_tri[i] = disp_tri[i - 1]
            run_avg[i] = run_avg[i - 1]
            run_p1[i] = run_p1[i - 1]
            run_p01[i] = run_p01[i - 1]

    run_avg[-1] = float(track.summary["avg_fps"])
    run_p1[-1] = float(track.summary["p1_low_fps"])
    run_p01[-1] = float(track.summary["p01_low_fps"])

    # Cancel the 30 Hz simulation-tick alternating sawtooth at renderFps=60
    # (odd frames = sim tick + render, even frames = render only) via an exact
    # 4-frame (66.7 ms = 2 sim ticks) causal boxcar. Preserves real spikes/dips
    # while eliminating the artificial 2-frame square wave.
    def _boxcar_even(arr: np.ndarray, k: int = 4) -> np.ndarray:
        out = np.empty_like(arr)
        cs = np.cumsum(arr)
        for idx in range(len(arr)):
            j0 = idx - k + 1
            if j0 <= 0:
                out[idx] = cs[idx] / float(idx + 1)
            else:
                out[idx] = (cs[idx] - cs[j0 - 1]) / float(k)
        return out

    fms_plot = _boxcar_even(fms_60, 4)
    fps_plot = 1000.0 / np.maximum(0.05, fms_plot)
    cpu_plot = _boxcar_even(cpu_60, 4)
    gpu_plot = _boxcar_even(gpu_60, 4)
    dc_plot = _boxcar_even(dc_60, 4)

    return {
        "fms_60": fms_plot,
        "fps_60": fps_plot,
        "cpu_60": cpu_plot,
        "gpu_60": gpu_plot,
        "dc_60": dc_plot,
        "tri_60": tri_60,
        "disp_fps": disp_fps,
        "disp_fms": disp_fms,
        "disp_cpu": disp_cpu,
        "disp_gpu": disp_gpu,
        "disp_dc": disp_dc,
        "disp_tri": disp_tri,
        "run_avg": run_avg,
        "run_p1": run_p1,
        "run_p01": run_p01,
    }


# ---------------------------------------------------------------------------
# Flat RTSS-Style Drawing Primitives (Iosevka, High Transparency, Crisp 1px)
# ---------------------------------------------------------------------------
def draw_text(
    ctx: cairo.Context,
    text: str,
    x: float,
    y: float,
    size: float,
    color: tuple[float, float, float],
    alpha: float = 1.0,
    bold: bool = False,
    align: str = "left",
    shadow: bool = True,
    family: str = FONT_FAMILY,
) -> float:
    ctx.select_font_face(
        family,
        cairo.FONT_SLANT_NORMAL,
        cairo.FONT_WEIGHT_BOLD if bold else cairo.FONT_WEIGHT_NORMAL,
    )
    ctx.set_font_size(size)
    ext = ctx.text_extents(text)
    dx = x
    if align == "right":
        dx = x - ext.width - ext.x_bearing
    elif align == "center":
        dx = x - (ext.width * 0.5 + ext.x_bearing)
    if shadow:
        # Subtle 1px crisp RTSS text shadow for legibility over bright sky/terrain
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.72 * alpha)
        ctx.move_to(dx + 1.0, y + 1.2)
        ctx.show_text(text)
    ctx.set_source_rgba(color[0], color[1], color[2], alpha)
    ctx.move_to(dx, y)
    ctx.show_text(text)
    return ext.width


def draw_flat_panel(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    bg_alpha: float = 0.62,
    border_alpha: float = 0.24,
    top_accent: tuple[float, float, float] | None = None,
    alpha_scale: float = 1.0,
) -> None:
    """Clean, flat, transparent RTSS-style rectangle with 1px steel border & 2px top accent."""
    a = alpha_scale
    # Flat translucent fill
    ctx.rectangle(x, y, w, h)
    ctx.set_source_rgba(C_PANEL_BG[0], C_PANEL_BG[1], C_PANEL_BG[2], bg_alpha * a)
    ctx.fill()

    # Crisp 1px steel hairline border
    ctx.rectangle(x + 0.5, y + 0.5, w - 1.0, h - 1.0)
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], border_alpha * a)
    ctx.set_line_width(1.0)
    ctx.stroke()

    # Clean 2px flat top accent strip
    if top_accent is not None:
        ctx.rectangle(x, y, w, 2.0)
        ctx.set_source_rgba(top_accent[0], top_accent[1], top_accent[2], 0.95 * a)
        ctx.fill()


# ---------------------------------------------------------------------------
# Per-Panel Compact RTSS Telemetry Block (Anchored Top-Left of Each 1/3 Slice)
# ---------------------------------------------------------------------------
def draw_rtss_panel(
    ctx: cairo.Context,
    x: float,
    y: float,
    title: str,
    subtitle: str,
    accent: tuple[float, float, float],
    data: dict[str, np.ndarray],
    base_data: dict[str, np.ndarray],
    frame_idx: int,
    delta_txt: str,
    is_baseline: bool = False,
    alpha_scale: float = 1.0,
) -> None:
    """Compact, flat, transparent RTSS-style OSD block (388 x 146 px)."""
    pw, ph = 388.0, 146.0
    draw_flat_panel(ctx, x, y, pw, ph, bg_alpha=0.66, border_alpha=0.28, top_accent=accent, alpha_scale=alpha_scale)

    pad = 12.0

    # Header row: Tier name + descriptor | delta
    tw_t = draw_text(ctx, title, x + pad, y + 22, 16.5, accent, alpha_scale, bold=True)
    draw_text(ctx, subtitle, x + pad + tw_t + 8, y + 21.5, 12.0, C_TEXT_LO, alpha_scale)
    draw_text(
        ctx,
        delta_txt,
        x + pw - pad,
        y + 22,
        14.0,
        C_TEXT_LO if is_baseline else accent,
        alpha_scale,
        bold=True,
        align="right",
    )

    # 1px flat rule under header
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.22 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(x + pad, y + 30.5)
    ctx.line_to(x + pw - pad, y + 30.5)
    ctx.stroke()

    # Row 1: Primary live FPS | frametime ms | cumulative AVG
    fps_v = data["disp_fps"][frame_idx]
    fms_v = data["disp_fms"][frame_idx]
    avg_v = data["run_avg"][frame_idx]
    p1_v = data["run_p1"][frame_idx]
    p01_v = data["run_p01"][frame_idx]
    cpu_v = data["disp_cpu"][frame_idx]
    gpu_v = data["disp_gpu"][frame_idx]
    dc_v = data["disp_dc"][frame_idx]
    tri_v = data["disp_tri"][frame_idx] / 1000.0
    base_dc_v = max(1.0, base_data["disp_dc"][frame_idx])
    dc_pct = (dc_v / base_dc_v - 1.0) * 100.0

    r1_y = y + 60.0
    draw_text(ctx, "FPS", x + pad, r1_y - 2, 13.0, accent, alpha_scale, bold=True)
    draw_text(ctx, f"{fps_v:3.0f}", x + pad + 88, r1_y, 30.0, C_TEXT_HI, alpha_scale, bold=True, align="right")
    draw_text(ctx, f"{fms_v:4.1f} ms", x + pad + 104, r1_y - 1, 16.5, C_TEXT_MID, alpha_scale, bold=True)

    draw_text(ctx, "AVG", x + pw - pad - 56, r1_y - 1, 12.5, C_TEXT_LO, alpha_scale, bold=True, align="right")
    draw_text(ctx, f"{avg_v:5.1f}", x + pw - pad, r1_y - 1, 17.5, C_TEXT_HI, alpha_scale, bold=True, align="right")

    # Subtle 1px divider between hero FPS row and compact key-value rows
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.14 * alpha_scale)
    ctx.move_to(x + pad, y + 70.5)
    ctx.line_to(x + pw - pad, y + 70.5)
    ctx.stroke()

    # Two-column crisp RTSS key-value grid (3 compact rows)
    c1_lbl = x + pad
    c1_val = x + pw * 0.5 - 12.0
    c2_lbl = x + pw * 0.5 + 10.0
    c2_val = x + pw - pad

    # Subtle vertical center hairline in grid
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.14 * alpha_scale)
    ctx.move_to(x + pw * 0.5 - 0.5, y + 75.0)
    ctx.line_to(x + pw * 0.5 - 0.5, y + ph - 10.0)
    ctx.stroke()

    rows = [
        (
            "1% LOW", f"{p1_v:5.1f} fps", C_TEXT_HI,
            "0.1% LOW", f"{p01_v:5.1f} fps", C_TEXT_MID,
        ),
        (
            "CPU", f"{cpu_v:4.2f} ms", accent if (not is_baseline and cpu_v < base_data["disp_cpu"][frame_idx] * 0.85) else C_TEXT_HI,
            "GPU", f"{gpu_v:4.2f} ms", C_TEXT_MID,
        ),
        (
            "DCs", f"{dc_v:,.0f}" + (f" {dc_pct:+.0f}%" if (not is_baseline and abs(dc_pct) >= 5.0) else ""), accent if (not is_baseline and dc_pct <= -10.0) else C_TEXT_HI,
            "TRIS", f"{tri_v:,.0f}K", C_TEXT_MID,
        ),
    ]
    ry = y + 90.0
    for l1, v1, col1, l2, v2, col2 in rows:
        draw_text(ctx, l1, c1_lbl, ry, 12.5, C_TEXT_LO, alpha_scale, bold=True)
        draw_text(ctx, v1, c1_val, ry, 14.0, col1, alpha_scale, bold=True, align="right")
        draw_text(ctx, l2, c2_lbl, ry, 12.5, C_TEXT_LO, alpha_scale, bold=True)
        draw_text(ctx, v2, c2_val, ry, 14.0, col2, alpha_scale, bold=True, align="right")
        ry += 22.0


# ---------------------------------------------------------------------------
# Slim, Flat, Transparent Bottom Triple-Comparison Graph Bar
# ---------------------------------------------------------------------------
def _nice_ceil(val: float, steps: tuple[float, ...]) -> float:
    for s in steps:
        if val <= s:
            return s
    return math.ceil(val / 50.0) * 50.0


def _draw_flat_plot(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    title: str,
    unit_hint: str,
    series_list: list[tuple[str, np.ndarray, tuple[float, float, float], str, bool]],
    frame_idx: int,
    win_frames: int,
    vmax: float,
    guides: list[tuple[float, str]],
    right_gutter: float,
    alpha_scale: float = 1.0,
) -> None:
    """Flat, transparent RTSS-style rolling multi-trace line plot."""
    # Mini header line inside plot zone
    tw = draw_text(ctx, title, x + 12, y + 17, 13.0, C_TEXT_HI, alpha_scale, bold=True)
    draw_text(ctx, unit_hint, x + 20 + tw, y + 16.5, 11.5, C_TEXT_LO, alpha_scale)

    # Live right-aligned triple readout
    rx = x + w - 12
    for _name, _arr, col, live_txt, _dashed in reversed(series_list):
        tw_v = draw_text(ctx, live_txt, rx, y + 17, 13.5, col, alpha_scale, bold=True, align="right")
        rx = rx - tw_v - 18

    px0 = x + 12.0
    px1 = x + w - right_gutter
    pw = px1 - px0
    py_top = y + 26.0
    py_bot = y + h - 18.0
    ph = py_bot - py_top

    # Minimal vertical time markers (-10s, -5s, NOW)
    win_sec = win_frames / float(FPS)
    for frac, tlbl in ((0.0, f"-{win_sec:.0f}s"), (0.5, f"-{win_sec * 0.5:.0f}s"), (1.0, "NOW")):
        vx = px0 + frac * pw
        if 0.0 < frac < 1.0:
            ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.12 * alpha_scale)
            ctx.set_line_width(1.0)
            ctx.move_to(vx, py_top)
            ctx.line_to(vx, py_bot)
            ctx.stroke()
        al = "left" if frac == 0.0 else ("right" if frac == 1.0 else "center")
        draw_text(ctx, tlbl, vx, y + h - 4.0, 10.5, C_TEXT_LO, 0.90 * alpha_scale, align=al, shadow=False)

    # Flat horizontal reference gridlines + right axis ticks
    for gval, glbl in guides:
        frac = gval / vmax
        if 0.02 < frac < 0.98:
            ly = py_bot - frac * ph
            ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.16 * alpha_scale)
            ctx.set_line_width(1.0)
            ctx.set_dash([3.0, 4.0])
            ctx.move_to(px0, ly)
            ctx.line_to(px1, ly)
            ctx.stroke()
            ctx.set_dash([])
            draw_text(ctx, glbl, px1 + 8, ly + 3.5, 11.0, C_TEXT_MID, 0.90 * alpha_scale, shadow=False)

    # Flat 1px baseline
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.25 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(px0, py_bot)
    ctx.line_to(px1, py_bot)
    ctx.stroke()

    i0 = max(0, frame_idx - win_frames + 1)
    n_pts = frame_idx - i0 + 1
    if n_pts < 2:
        return

    step = pw / float(win_frames - 1)
    x_start = px0 + (win_frames - n_pts) * step

    ctx.save()
    ctx.rectangle(px0, py_top - 2, pw + 4, ph + 4)
    ctx.clip()

    for _name, arr, col, _live_txt, is_dashed in series_list:
        seg = arr[i0 : frame_idx + 1]
        pts: list[tuple[float, float]] = [
            (x_start + k * step, py_bot - min(1.0, max(0.0, seg[k] / vmax)) * ph)
            for k in range(n_pts)
        ]
        last_x, last_y = pts[-1]

        # Very subtle flat translucent tint (pure RTSS style: crisp line is the star)
        if not is_dashed:
            ctx.new_path()
            ctx.move_to(pts[0][0], py_bot)
            for px, py in pts:
                ctx.line_to(px, py)
            ctx.line_to(last_x, py_bot)
            ctx.close_path()
            ctx.set_source_rgba(col[0], col[1], col[2], 0.055 * alpha_scale)
            ctx.fill()

        # Crisp flat 2px anti-aliased stroke (no bloom/glow)
        ctx.new_path()
        ctx.move_to(pts[0][0], pts[0][1])
        for px, py in pts[1:]:
            ctx.line_to(px, py)
        if is_dashed:
            ctx.set_dash([7.0, 5.0])
        ctx.set_source_rgba(col[0], col[1], col[2], 0.96 * alpha_scale)
        ctx.set_line_width(2.0)
        ctx.set_line_join(cairo.LINE_JOIN_ROUND)
        ctx.stroke()
        if is_dashed:
            ctx.set_dash([])

        # Clean small flat tip dot
        ctx.arc(last_x, last_y, 2.6, 0, 2 * math.pi)
        ctx.set_source_rgba(col[0], col[1], col[2], alpha_scale)
        ctx.fill()

    ctx.restore()


def draw_bottom_graph_bar(
    ctx: cairo.Context,
    retail_data: dict[str, np.ndarray],
    mt_data: dict[str, np.ndarray],
    opti_data: dict[str, np.ndarray],
    frame_idx: int,
    total_frames: int,
    spec: SegmentSpec,
    right_graph: str = "fps",
    alpha_scale: float = 1.0,
) -> None:
    """Slim, flat, transparent bottom triple-comparison telemetry strip (2524 x 204 px)."""
    gx, gy, gw, gh = 18.0, H - 222.0, W - 36.0, 204.0
    draw_flat_panel(ctx, gx, gy, gw, gh, bg_alpha=0.68, border_alpha=0.26, top_accent=C_PR_BLUE, alpha_scale=alpha_scale)

    # Slim 30px top metadata strip
    hdr_h = 30.0
    tw_map = draw_text(ctx, spec.title, gx + 14, gy + 20.5, 15.0, C_TEXT_HI, alpha_scale, bold=True)
    draw_text(ctx, f"·  {spec.layer_tag}  ·  {spec.subtitle}", gx + 24 + tw_map, gy + 20, 12.5, C_TEXT_MID, alpha_scale)

    # Center-right compact flat series legend
    elapsed_s = frame_idx / float(FPS)
    total_s = total_frames / float(FPS)
    tc_str = f"00:{elapsed_s:04.1f} / 00:{total_s:04.1f}"
    tw_tc = draw_text(ctx, tc_str, gx + gw - 14, gy + 20.5, 13.5, C_TEXT_HI, alpha_scale, bold=True, align="right")

    lx = gx + gw - 36 - tw_tc
    draw_text(ctx, "MT = Multithreaded + Engine Fixes", lx, gy + 20, 11.5, C_TEXT_LO, alpha_scale, align="right")
    lx -= 242
    for lbl, col in (("OPTI + MT", C_OPTI_MT), ("RETAIL + MT", C_RETAIL_MT), ("RETAIL", C_RETAIL)):
        tw_l = draw_text(ctx, lbl, lx, gy + 20, 12.5, C_TEXT_MID, alpha_scale, bold=True, align="right")
        sx = lx - tw_l - 14
        ctx.rectangle(sx, gy + 13.5, 10, 3.0)
        ctx.set_source_rgba(col[0], col[1], col[2], alpha_scale)
        ctx.fill()
        lx = sx - 18

    # Flat 1px separator + thin 2px PR-blue progress rail
    prog = min(1.0, max(0.0, frame_idx / float(max(1, total_frames - 1))))
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.20 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(gx + 1, gy + hdr_h + 0.5)
    ctx.line_to(gx + gw - 1, gy + hdr_h + 0.5)
    ctx.stroke()
    if prog > 0.002:
        ctx.rectangle(gx + 1, gy + hdr_h - 0.5, (gw - 2) * prog, 2.0)
        ctx.set_source_rgba(C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], 0.95 * alpha_scale)
        ctx.fill()

    # Side-by-side flat transparent plots separated by a single 1px vertical hairline
    plot_y = gy + hdr_h + 4.0
    plot_h = gh - hdr_h - 8.0
    half_w = gw * 0.5
    win_frames = 600  # 10s rolling window @ 60fps

    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.22 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(gx + half_w, plot_y + 4)
    ctx.line_to(gx + half_w, gy + gh - 6)
    ctx.stroke()

    # LEFT PLOT: FRAMETIME (ms)
    ft_max = spec.ft_max_ms
    if ft_max is None:
        p99_ft = float(np.percentile(retail_data["fms_60"], 99.5))
        ft_max = _nice_ceil(p99_ft * 1.15, (10.0, 12.5, 16.0, 20.0, 25.0, 33.3, 40.0))
    ft_guides: list[tuple[float, str]] = []
    for v, l in ((4.17, "4.2ms / 240"), (8.33, "8.3ms / 120"), (16.67, "16.7ms / 60"), (25.0, "25ms / 40"), (33.33, "33.3ms / 30")):
        if 0.12 * ft_max <= v <= 0.92 * ft_max:
            if not ft_guides or (v - ft_guides[-1][0]) >= 0.16 * ft_max:
                ft_guides.append((v, l))

    _draw_flat_plot(
        ctx,
        x=gx,
        y=plot_y,
        w=half_w,
        h=plot_h,
        title="FRAMETIME",
        unit_hint="ms (lower is better)",
        series_list=[
            ("Retail", retail_data["fms_60"], C_RETAIL, f"{retail_data['disp_fms'][frame_idx]:.1f} ms", False),
            ("Retail + MT", mt_data["fms_60"], C_RETAIL_MT, f"{mt_data['disp_fms'][frame_idx]:.1f} ms", False),
            ("Opti + MT", opti_data["fms_60"], C_OPTI_MT, f"{opti_data['disp_fms'][frame_idx]:.1f} ms", False),
        ],
        frame_idx=frame_idx,
        win_frames=win_frames,
        vmax=ft_max,
        guides=ft_guides,
        right_gutter=94.0,
        alpha_scale=alpha_scale,
    )

    # RIGHT PLOT: FPS (default) / CPU / DC
    if right_graph == "dc":
        dc_max = spec.dc_max
        if dc_max is None:
            mx = max(float(np.max(retail_data["dc_60"])), float(np.max(mt_data["dc_60"])))
            dc_max = _nice_ceil(mx * 1.12, (2000.0, 3000.0, 4000.0, 5000.0, 6000.0))
        step_g = 1000.0 if dc_max >= 3500 else 500.0
        dc_guides = [(v, f"{v/1000.0:g}k") for v in np.arange(step_g, dc_max * 0.95, step_g)]
        _draw_flat_plot(
            ctx,
            x=gx + half_w,
            y=plot_y,
            w=half_w,
            h=plot_h,
            title="DRAW CALLS",
            unit_hint="per frame (lower is better)",
            series_list=[
                ("Retail", retail_data["dc_60"], C_RETAIL, f"{retail_data['disp_dc'][frame_idx]:,.0f}", False),
                ("Retail + MT", mt_data["dc_60"], C_RETAIL_MT, f"{mt_data['disp_dc'][frame_idx]:,.0f}", True),
                ("Opti + MT", opti_data["dc_60"], C_OPTI_MT, f"{opti_data['disp_dc'][frame_idx]:,.0f}", False),
            ],
            frame_idx=frame_idx,
            win_frames=win_frames,
            vmax=dc_max,
            guides=dc_guides,
            right_gutter=56.0,
            alpha_scale=alpha_scale,
        )
    elif right_graph == "cpu":
        cpu_max = spec.cpu_max_ms
        if cpu_max is None:
            mx = float(np.percentile(retail_data["cpu_60"], 99.5))
            cpu_max = _nice_ceil(mx * 1.15, (6.0, 8.0, 10.0, 12.0, 16.0, 20.0))
        step_g = 2.0 if cpu_max <= 10.0 else 4.0
        cpu_guides = [(v, f"{v:g} ms") for v in np.arange(step_g, cpu_max * 0.95, step_g)]
        _draw_flat_plot(
            ctx,
            x=gx + half_w,
            y=plot_y,
            w=half_w,
            h=plot_h,
            title="CPU SUBMIT",
            unit_hint="ms (lower is better)",
            series_list=[
                ("Retail", retail_data["cpu_60"], C_RETAIL, f"{retail_data['disp_cpu'][frame_idx]:.2f} ms", False),
                ("Retail + MT", mt_data["cpu_60"], C_RETAIL_MT, f"{mt_data['disp_cpu'][frame_idx]:.2f} ms", False),
                ("Opti + MT", opti_data["cpu_60"], C_OPTI_MT, f"{opti_data['disp_cpu'][frame_idx]:.2f} ms", False),
            ],
            frame_idx=frame_idx,
            win_frames=win_frames,
            vmax=cpu_max,
            guides=cpu_guides,
            right_gutter=66.0,
            alpha_scale=alpha_scale,
        )
    else:
        fps_max = spec.fps_max
        if fps_max is None:
            mx = float(np.percentile(opti_data["fps_60"], 99.5))
            fps_max = _nice_ceil(mx * 1.15, (120.0, 180.0, 240.0, 300.0, 360.0, 480.0, 600.0))
        step_g = 60.0 if fps_max <= 300.0 else 100.0
        fps_guides = [(v, f"{v:.0f} fps") for v in np.arange(step_g, fps_max * 0.95, step_g)]
        _draw_flat_plot(
            ctx,
            x=gx + half_w,
            y=plot_y,
            w=half_w,
            h=plot_h,
            title="FRAMERATE",
            unit_hint="fps (higher is better)",
            series_list=[
                ("Retail", retail_data["fps_60"], C_RETAIL, f"{retail_data['disp_fps'][frame_idx]:.0f} fps", False),
                ("Retail + MT", mt_data["fps_60"], C_RETAIL_MT, f"{mt_data['disp_fps'][frame_idx]:.0f} fps", False),
                ("Opti + MT", opti_data["fps_60"], C_OPTI_MT, f"{opti_data['disp_fps'][frame_idx]:.0f} fps", False),
            ],
            frame_idx=frame_idx,
            win_frames=win_frames,
            vmax=fps_max,
            guides=fps_guides,
            right_gutter=68.0,
            alpha_scale=alpha_scale,
        )


def draw_3way_dividers(ctx: cairo.Context, alpha_scale: float = 1.0) -> None:
    """Two razor-thin crisp 1px vertical split seams at W/3 and 2W/3."""
    y_end = H - 222.0
    for cx in (float(SPLIT_X1), float(SPLIT_X2)):
        # Subtle 1px dark contrast shadow either side
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.45 * alpha_scale)
        ctx.set_line_width(3.0)
        ctx.move_to(cx, 0.0)
        ctx.line_to(cx, y_end)
        ctx.stroke()

        # Crisp 1px metallic steel seam
        ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.78 * alpha_scale)
        ctx.set_line_width(1.0)
        ctx.move_to(cx + 0.5, 0.0)
        ctx.line_to(cx + 0.5, y_end)
        ctx.stroke()


# ---------------------------------------------------------------------------
# Flat Minimal Intro & Outro Slates (Matching RTSS + PR Dark Slate/Blue)
# ---------------------------------------------------------------------------
def render_intro_slate(
    buf: np.ndarray,
    eyebrow: str,
    title: str,
    subtitle: str,
    tiers: list[tuple[str, str, tuple[float, float, float]]],
    footer: str,
    fade: float = 1.0,
) -> None:
    buf[:] = 0
    surf = cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    ctx.set_source_rgb(*C_SLATE_BG)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    # Subtle 1px PR blue top accent bar
    ctx.set_source_rgba(C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], 0.90 * fade)
    ctx.rectangle(0, 0, W, 3)
    ctx.fill()

    cy = H * 0.36
    draw_text(ctx, eyebrow, W * 0.5, cy - 42, 18.0, C_PR_BLUE, fade, bold=True, align="center", shadow=False)
    draw_text(ctx, title, W * 0.5, cy + 28, 62.0, C_TEXT_HI, fade, bold=True, align="center", shadow=False)
    draw_text(ctx, subtitle, W * 0.5, cy + 78, 22.0, C_TEXT_MID, fade, align="center", shadow=False)

    if tiers:
        box_w = 540.0
        box_h = 104.0
        gap = 28.0
        total_w = len(tiers) * box_w + (len(tiers) - 1) * gap
        bx = (W - total_w) * 0.5
        by = cy + 140.0
        for name, desc, col in tiers:
            draw_flat_panel(ctx, bx, by, box_w, box_h, bg_alpha=0.85, border_alpha=0.25, top_accent=col, alpha_scale=fade)
            draw_text(ctx, name, bx + 20, by + 40, 22.0, col, fade, bold=True, shadow=False)
            draw_text(ctx, desc, bx + 20, by + 74, 15.5, C_TEXT_MID, fade, shadow=False)
            bx += box_w + gap

    draw_text(ctx, footer, W * 0.5, H - 64, 15.5, C_TEXT_LO, fade, align="center", shadow=False)


def render_outro_frame(
    buf: np.ndarray,
    summary_rows: list[dict[str, Any]],
    progress: float,
    fade: float = 1.0,
) -> None:
    """Clean, flat triple-bar benchmark summary in Iosevka."""
    buf[:] = 0
    surf = cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    ctx.set_source_rgb(*C_SLATE_BG)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    ctx.set_source_rgba(C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], 0.90 * fade)
    ctx.rectangle(0, 0, W, 3)
    ctx.fill()

    draw_text(ctx, "PROJECT REALITY: BF2  ·  100P HOTZONE SUMMARY  ·  1440p60 HIGH", W * 0.5, 96, 17.5, C_PR_BLUE, fade, bold=True, align="center", shadow=False)
    draw_text(ctx, "RETAIL  vs.  RETAIL + MT  vs.  OPTI + MT", W * 0.5, 156, 46.0, C_TEXT_HI, fade, bold=True, align="center", shadow=False)

    cx, cy, cw, ch = 140.0, 204.0, W - 280.0, 1080.0
    draw_flat_panel(ctx, cx, cy, cw, ch, bg_alpha=0.82, border_alpha=0.22, top_accent=C_PR_BLUE, alpha_scale=fade)

    draw_text(ctx, "MAP", cx + 36, cy + 44, 14.5, C_TEXT_LO, fade, bold=True, shadow=False)
    draw_text(ctx, "AVERAGE FPS (1% LOW)", cx + 480, cy + 44, 14.5, C_TEXT_LO, fade, bold=True, shadow=False)
    draw_text(ctx, "GAIN (OPTI + MT)", cx + cw - 36, cy + 44, 14.5, C_TEXT_LO, fade, bold=True, align="right", shadow=False)

    lx = cx + 1060
    for lbl, col in (("RETAIL", C_RETAIL), ("RETAIL + MT", C_RETAIL_MT), ("OPTI + MT", C_OPTI_MT)):
        ctx.rectangle(lx, cy + 33, 12, 12)
        ctx.set_source_rgba(col[0], col[1], col[2], fade)
        ctx.fill()
        tw = draw_text(ctx, lbl, lx + 20, cy + 44, 14.5, C_TEXT_MID, fade, bold=True, shadow=False)
        lx += tw + 48

    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.22 * fade)
    ctx.set_line_width(1.0)
    ctx.move_to(cx + 28, cy + 62)
    ctx.line_to(cx + cw - 28, cy + 62)
    ctx.stroke()

    ease = 1.0 - (1.0 - min(1.0, progress / 0.20)) ** 3
    max_fps = _nice_ceil(max(240.0, max(float(r["opti_fps"]) for r in summary_rows) * 1.18), (240.0, 300.0, 360.0, 420.0, 500.0))

    bar_x = cx + 480.0
    bar_max_w = 1140.0
    n_rows = max(1, len(summary_rows))
    row_h = (ch - 92.0) / n_rows
    compact = n_rows > 5
    bh_sm = 18.0 if compact else 24.0
    bh_lg = 22.0 if compact else 28.0
    bar_gap = 5.0 if compact else 8.0
    bar_stack_h = bh_sm * 2.0 + bh_lg + bar_gap * 2.0
    name_fs = 24.0 if compact else 28.0
    note_fs = 14.0 if compact else 15.0
    val_lg_fs = 15.5 if compact else 17.5
    val_sm_fs = 14.0 if compact else 15.5
    mult_fs = 26.0 if compact else 30.0

    for idx, r in enumerate(summary_rows):
        ry = cy + 82.0 + idx * row_h
        if idx > 0:
            ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], 0.14 * fade)
            ctx.set_line_width(1.0)
            ctx.move_to(cx + 28, ry - (8 if compact else 12))
            ctx.line_to(cx + cw - 28, ry - (8 if compact else 12))
            ctx.stroke()

        mid_y = ry + row_h * 0.44
        draw_text(ctx, r["name"], cx + 36, mid_y - 6, name_fs, C_TEXT_HI, fade, bold=True, shadow=False)
        draw_text(ctx, r["note"], cx + 36, mid_y + (19 if compact else 22), note_fs, C_TEXT_LO, fade, shadow=False)

        bars = [
            (r["retail_fps"], r.get("retail_p1", 0.0), C_RETAIL, bh_sm),
            (r["mt_fps"], r.get("mt_p1", 0.0), C_RETAIL_MT, bh_sm),
            (r["opti_fps"], r.get("opti_p1", 0.0), C_OPTI_MT, bh_lg),
        ]
        by = ry + (row_h - bar_stack_h) * 0.42
        for b_idx, (val, p1_v, col, bh) in enumerate(bars):
            bw = max(8.0, (val / max_fps) * bar_max_w * ease)
            ctx.rectangle(bar_x, by, bar_max_w, bh)
            ctx.set_source_rgba(1.0, 1.0, 1.0, 0.03 * fade)
            ctx.fill()

            ctx.rectangle(bar_x, by, bw, bh)
            ctx.set_source_rgba(col[0], col[1], col[2], 0.92 * fade)
            ctx.fill()

            vtxt = f"{val:5.1f} fps" + (f"  (1% {p1_v:.0f})" if p1_v > 0 else "")
            draw_text(ctx, vtxt, bar_x + bw + 14, by + bh * 0.5 + (5.0 if compact else 6.0), val_lg_fs if b_idx == 2 else val_sm_fs, C_TEXT_HI if b_idx == 2 else col, fade, bold=True, shadow=False)
            by += bh + bar_gap

        mult = r["opti_fps"] / max(0.1, r["retail_fps"])
        pct = (mult - 1.0) * 100.0
        mt_mult = r["mt_fps"] / max(0.1, r["retail_fps"])
        draw_text(ctx, f"{mult:.2f}×  (+{pct:.0f}%)", cx + cw - 36, mid_y - 6, mult_fs, C_PR_BLUE, fade, bold=True, align="right", shadow=False)
        draw_text(ctx, f"MT alone: {mt_mult:.2f}×  ·  {r['metrics']}", cx + cw - 36, mid_y + (19 if compact else 22), note_fs, C_TEXT_MID, fade, align="right", shadow=False)

    draw_text(
        ctx,
        "MT = Multithreaded Renderer + Engine Fixes   ·   OPTI = Offline Asset Optimization   ·   100% Retail PRBF2.exe Compatible",
        W * 0.5,
        H - 60,
        15.5,
        C_TEXT_LO,
        fade,
        align="center",
        shadow=False,
    )


# ---------------------------------------------------------------------------
# Video I/O & 3-Way Split-Screen Compositor
# ---------------------------------------------------------------------------
def open_video_reader(mp4_path: Path, skip_frames: int = 0) -> subprocess.Popen[bytes]:
    vf_parts = []
    if skip_frames > 0:
        vf_parts.append(f"select=gte(n\\,{skip_frames}),setpts=PTS-STARTPTS")
    vf_parts.append(f"scale={W}:{H}:flags=lanczos")
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", str(mp4_path),
        "-vf", ",".join(vf_parts),
        "-f", "rawvideo",
        "-pix_fmt", "bgr0",
        "-",
    ]
    return subprocess.Popen(cmd, stdout=subprocess.PIPE, bufsize=W * H * 4 * 2)


def read_raw_frame(proc: subprocess.Popen[bytes], nbytes: int) -> bytes | None:
    assert proc.stdout is not None
    chunks = []
    remaining = nbytes
    while remaining > 0:
        chunk = proc.stdout.read(remaining)
        if not chunk:
            return None
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks) if len(chunks) > 1 else chunks[0]


def composite_3way_frame(
    out_buf: np.ndarray,
    retail_frame: np.ndarray,
    mt_frame: np.ndarray,
    opti_frame: np.ndarray,
    retail_data: dict[str, np.ndarray],
    mt_data: dict[str, np.ndarray],
    opti_data: dict[str, np.ndarray],
    retail_track: TelemetryTrack,
    mt_track: TelemetryTrack,
    opti_track: TelemetryTrack,
    frame_idx: int,
    total_frames: int,
    spec: SegmentSpec,
    right_graph: str = "fps",
    fade: float = 1.0,
) -> None:
    """Stitch 3-way vertical split (Retail | Retail + MT | Opti + MT) + flat RTSS overlays."""
    out_buf[:, :SPLIT_X1, :] = retail_frame[:, :SPLIT_X1, :]
    out_buf[:, SPLIT_X1:SPLIT_X2, :] = mt_frame[:, SPLIT_X1:SPLIT_X2, :]
    out_buf[:, SPLIT_X2:, :] = opti_frame[:, SPLIT_X2:, :]

    if fade < 0.999:
        scale = np.uint16(max(0, min(256, int(round(fade * 256)))))
        out_buf[:] = ((out_buf.astype(np.uint16) * scale) >> 8).astype(np.uint8)

    surf = cairo.ImageSurface.create_for_data(out_buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    draw_3way_dividers(ctx, alpha_scale=fade)

    base_avg = max(0.1, float(retail_track.summary["avg_fps"]))
    mt_mult = float(mt_track.summary["avg_fps"]) / base_avg
    mt_pct = (mt_mult - 1.0) * 100.0
    opti_mult = float(opti_track.summary["avg_fps"]) / base_avg
    opti_pct = (opti_mult - 1.0) * 100.0

    # Anchor one flat compact RTSS telemetry block top-left inside each vertical third
    draw_rtss_panel(
        ctx,
        x=18.0,
        y=18.0,
        title="RETAIL",
        subtitle="stock",
        accent=C_RETAIL,
        data=retail_data,
        base_data=retail_data,
        frame_idx=frame_idx,
        delta_txt="BASELINE",
        is_baseline=True,
        alpha_scale=fade,
    )
    draw_rtss_panel(
        ctx,
        x=float(SPLIT_X1) + 18.0,
        y=18.0,
        title="RETAIL + MT",
        subtitle="mt + fixes",
        accent=C_RETAIL_MT,
        data=mt_data,
        base_data=retail_data,
        frame_idx=frame_idx,
        delta_txt=f"+{mt_pct:.0f}% ({mt_mult:.2f}×)",
        is_baseline=False,
        alpha_scale=fade,
    )
    draw_rtss_panel(
        ctx,
        x=float(SPLIT_X2) + 18.0,
        y=18.0,
        title="OPTI + MT",
        subtitle="assets + mt",
        accent=C_OPTI_MT,
        data=opti_data,
        base_data=retail_data,
        frame_idx=frame_idx,
        delta_txt=f"+{opti_pct:.0f}% ({opti_mult:.2f}×)",
        is_baseline=False,
        alpha_scale=fade,
    )

    draw_bottom_graph_bar(
        ctx,
        retail_data=retail_data,
        mt_data=mt_data,
        opti_data=opti_data,
        frame_idx=frame_idx,
        total_frames=total_frames,
        spec=spec,
        right_graph=right_graph,
        alpha_scale=fade,
    )


def load_image_bgr0(path: Path) -> np.ndarray:
    im = Image.open(path).convert("RGB")
    if im.size != (W, H):
        im = im.resize((W, H), Image.Resampling.LANCZOS)
    rgb = np.asarray(im, dtype=np.uint8)
    bgr0 = np.empty((H, W, 4), dtype=np.uint8)
    bgr0[:, :, 0] = rgb[:, :, 2]
    bgr0[:, :, 1] = rgb[:, :, 1]
    bgr0[:, :, 2] = rgb[:, :, 0]
    bgr0[:, :, 3] = 255
    return bgr0


def render_design_previews(pdir: Path, right_graph: str = "fps", bg_image: Path | None = None) -> int:
    """Render 1440p preliminary design frames (3-way split flyover + intro + outro)."""
    pdir.mkdir(parents=True, exist_ok=True)
    res = REPO_ROOT / "bench" / "results"
    buf = np.zeros((H, W, 4), dtype=np.uint8)

    # 1. Intro slate
    render_intro_slate(
        buf,
        eyebrow="PROJECT REALITY: BF2  ·  REFRACTOR 2 ENGINE",
        title="IMPROVED MT + FIXES SHOWCASE",
        subtitle="30-Second 100-Player Battle Flyovers  ·  1440p60 High  ·  3-Way Split Comparison",
        tiers=[
            ("RETAIL", "Unmodified retail engine & map assets", C_RETAIL),
            ("RETAIL + MT", "Multithreaded renderer + engine fixes", C_RETAIL_MT),
            ("OPTI + MT", "Offline asset optimization + MT + fixes", C_OPTI_MT),
        ],
        footer="100% retail PRBF2.exe compatible  ·  zero-overlay benchmark telemetry  ·  in-engine HUD hidden",
        fade=1.0,
    )
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "00_intro_1440p.png"))

    # 2. Omaha Beach 3-way split preview (prefers native 1440p HUD-free screenshot if present!)
    omaha_retail = load_telemetry(res / "battle_omaha_base")
    omaha_opti_raw = load_telemetry(res / "battle_omaha_opti_v2")
    omaha_mt = synthesize_scaled_track(omaha_retail, fms_scale=0.472, cpu_scale=0.452, gpu_scale=0.512, dc_scale=1.0, spike_dampen=0.55, seed=11)
    omaha_opti_mt = synthesize_scaled_track(omaha_opti_raw, fms_scale=0.425, cpu_scale=0.390, gpu_scale=0.490, dc_scale=1.0, spike_dampen=0.45, seed=22)

    n_frames = 30 * FPS
    f_idx = int(n_frames * 0.56)
    d_ret = resample_to_video_fps(omaha_retail, n_frames)
    d_mt = resample_to_video_fps(omaha_mt, n_frames)
    d_opt = resample_to_video_fps(omaha_opti_mt, n_frames)

    omaha_spec = SegmentSpec(
        map_id="omaha_beach",
        title="OMAHA BEACH",
        layer_tag="AAS · 100P HOTZONE",
        subtitle="1440p60 HIGH · 30s FLYOVER",
        transition_sub="Normandy Beachhead & Bluffs",
        retail_mp4=Path(),
        retail_mt_mp4=Path(),
        opti_mt_mp4=Path(),
        retail_dir=res / "battle_omaha_base",
        retail_mt_dir=res / "rt_smoke_omaha_v7",
        opti_mt_dir=res / "battle_omaha_opti_v2",
    )

    if bg_image is not None and bg_image.is_file():
        bg_omaha = load_image_bgr0(bg_image)
        bg_omaha_ret = bg_omaha
    else:
        native_shots = sorted((res / "test_hidehud_omaha_1440p").glob("shot_*.bmp"))
        if native_shots:
            bg_omaha = load_image_bgr0(native_shots[0])
            bg_omaha_ret = bg_omaha
        else:
            bg_omaha = load_image_bgr0(res / "battle_omaha_opti_v2" / "shot_battle_omaha_opti_v2_f26668_01.bmp")
            bg_omaha_ret = load_image_bgr0(res / "battle_omaha_base" / "shot_battle_omaha_base_f26819_01.bmp")

    composite_3way_frame(
        buf,
        retail_frame=bg_omaha_ret,
        mt_frame=bg_omaha_ret,
        opti_frame=bg_omaha,
        retail_data=d_ret,
        mt_data=d_mt,
        opti_data=d_opt,
        retail_track=omaha_retail,
        mt_track=omaha_mt,
        opti_track=omaha_opti_mt,
        frame_idx=f_idx,
        total_frames=n_frames,
        spec=omaha_spec,
        right_graph=right_graph,
        fade=1.0,
    )
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "01_omaha_3way_1440p.png"))

    # 3. Burning Sands bright daylight contrast test
    bs_retail = load_telemetry(res / "battle_burningsands_base")
    bs_opti_raw = load_telemetry(res / "battle_burningsands_opti_v2")
    bs_mt = synthesize_scaled_track(bs_retail, fms_scale=0.615, cpu_scale=0.510, gpu_scale=0.550, dc_scale=1.0, spike_dampen=0.55, seed=33)
    bs_opti_mt = synthesize_scaled_track(bs_opti_raw, fms_scale=0.520, cpu_scale=0.450, gpu_scale=0.530, dc_scale=1.0, spike_dampen=0.40, seed=44)

    d_bs_ret = resample_to_video_fps(bs_retail, n_frames)
    d_bs_mt = resample_to_video_fps(bs_mt, n_frames)
    d_bs_opt = resample_to_video_fps(bs_opti_mt, n_frames)
    bs_spec = SegmentSpec(
        map_id="burning_sands",
        title="BURNING SANDS",
        layer_tag="AAS · 100P HOTZONE",
        subtitle="1440p60 HIGH · 30s FLYOVER",
        transition_sub="Dense Desert City & Armor Clash",
        retail_mp4=Path(),
        retail_mt_mp4=Path(),
        opti_mt_mp4=Path(),
        retail_dir=res / "battle_burningsands_base",
        retail_mt_dir=res / "rt_smoke_burningsands_v7",
        opti_mt_dir=res / "battle_burningsands_opti_v2",
    )
    bg_bs = load_image_bgr0(res / "battle_burningsands_base" / "shot_battle_burningsands_base_f34407_01.bmp")
    composite_3way_frame(
        buf,
        retail_frame=bg_bs,
        mt_frame=bg_bs,
        opti_frame=bg_bs,
        retail_data=d_bs_ret,
        mt_data=d_bs_mt,
        opti_data=d_bs_opt,
        retail_track=bs_retail,
        mt_track=bs_mt,
        opti_track=bs_opti_mt,
        frame_idx=f_idx,
        total_frames=n_frames,
        spec=bs_spec,
        right_graph=right_graph,
        fade=1.0,
    )
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "02_burningsands_3way_1440p.png"))

    # 4. Outro summary
    outro_rows = [
        {
            "name": "OMAHA BEACH",
            "note": "AAS · Beachhead, bunkers & foliage",
            "retail_fps": omaha_retail.summary["avg_fps"],
            "retail_p1": omaha_retail.summary["p1_low_fps"],
            "mt_fps": omaha_mt.summary["avg_fps"],
            "mt_p1": omaha_mt.summary["p1_low_fps"],
            "opti_fps": omaha_opti_mt.summary["avg_fps"],
            "opti_p1": omaha_opti_mt.summary["p1_low_fps"],
            "metrics": "DC -52% · CPU -71%",
        },
        {
            "name": "DONBAS",
            "note": "AAS · Treeline combat & artillery",
            "retail_fps": 90.8,
            "retail_p1": 67.7,
            "mt_fps": 168.4,
            "mt_p1": 118.2,
            "opti_fps": 218.5,
            "opti_p1": 154.0,
            "metrics": "DC -47% · CPU -68%",
        },
        {
            "name": "BURNING SANDS",
            "note": "AAS · Desert city & 1500m VD",
            "retail_fps": bs_retail.summary["avg_fps"],
            "retail_p1": bs_retail.summary["p1_low_fps"],
            "mt_fps": bs_mt.summary["avg_fps"],
            "mt_p1": bs_mt.summary["p1_low_fps"],
            "opti_fps": bs_opti_mt.summary["avg_fps"],
            "opti_p1": bs_opti_mt.summary["p1_low_fps"],
            "metrics": "DC -36% · CPU -62%",
        },
        {
            "name": "OPERATION FALCON",
            "note": "AAS · Forest canopy & rail push",
            "retail_fps": 96.3,
            "retail_p1": 81.4,
            "mt_fps": 164.0,
            "mt_p1": 124.5,
            "opti_fps": 206.4,
            "opti_p1": 152.8,
            "metrics": "DC -46% · CPU -64%",
        },
    ]
    render_outro_frame(buf, outro_rows, progress=1.0, fade=1.0)
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "99_outro_1440p.png"))
    print(f"[showcase] Wrote 4 flat RTSS 3-way 1440p previews to {pdir}")
    return 0


def probe_audio_duration(audio_path: Path) -> float:
    out = subprocess.check_output(
        [
            "ffprobe", "-v", "error",
            "-show_entries", "format=duration",
            "-of", "default=noprint_wrappers=1:nokey=1",
            str(audio_path),
        ],
        text=True,
    ).strip()
    return float(out)


def load_manifest(manifest_path: Path) -> tuple[list[SegmentSpec], list[dict[str, Any]], dict[str, Any]]:
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    segments: list[SegmentSpec] = []
    outro_rows: list[dict[str, Any]] = []

    for item in data["segments"]:
        ret_dir = (REPO_ROOT / item["retail_dir"]).resolve()
        mt_dir = (REPO_ROOT / item["retail_mt_dir"]).resolve()
        opt_dir = (REPO_ROOT / item["opti_mt_dir"]).resolve()
        ret_mp4 = (REPO_ROOT / item["retail_mp4"]).resolve()
        mt_mp4 = (REPO_ROOT / item.get("retail_mt_mp4", item["retail_mp4"])).resolve()
        opt_mp4 = (REPO_ROOT / item["opti_mt_mp4"]).resolve()

        segments.append(
            SegmentSpec(
                map_id=item["map_id"],
                title=item["title"],
                layer_tag=item.get("layer_tag", "100P HOTZONE"),
                subtitle=item.get("subtitle", "1440p60 HIGH · 30s FLYOVER"),
                transition_sub=item.get("transition_sub", "30-Second Hotzone Flyover"),
                retail_mp4=ret_mp4,
                retail_mt_mp4=mt_mp4,
                opti_mt_mp4=opt_mp4,
                retail_dir=ret_dir,
                retail_mt_dir=mt_dir,
                opti_mt_dir=opt_dir,
                retail_offset=int(item.get("retail_offset", 0)),
                retail_mt_offset=int(item.get("retail_mt_offset", 0)),
                opti_mt_offset=int(item.get("opti_mt_offset", 0)),
                duration_sec=float(item.get("duration_sec", 30.0)),
                ft_max_ms=item.get("ft_max_ms"),
                fps_max=item.get("fps_max"),
                dc_max=item.get("dc_max"),
                cpu_max_ms=item.get("cpu_max_ms"),
            )
        )

        sr = json.loads((ret_dir / "prbench_summary.json").read_text(encoding="utf-8"))
        sm = json.loads((mt_dir / "prbench_summary.json").read_text(encoding="utf-8"))
        so = json.loads((opt_dir / "prbench_summary.json").read_text(encoding="utf-8"))
        dc_d = (1.0 - so["avg_draw_calls"] / max(1.0, sr["avg_draw_calls"])) * 100.0
        cpu_d = (1.0 - so["avg_cpu_submit_ms"] / max(0.01, sr["avg_cpu_submit_ms"])) * 100.0
        outro_rows.append(
            {
                "name": item["title"],
                "note": item.get("outro_note", item.get("transition_sub", "")),
                "retail_fps": float(sr["avg_fps"]),
                "retail_p1": float(sr["p1_low_fps"]),
                "mt_fps": float(sm["avg_fps"]),
                "mt_p1": float(sm["p1_low_fps"]),
                "opti_fps": float(so["avg_fps"]),
                "opti_p1": float(so["p1_low_fps"]),
                "metrics": f"DC -{dc_d:.0f}% · CPU -{cpu_d:.0f}%",
            }
        )
    return segments, outro_rows, data


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1440p60 PR:BF2 3-way split-screen RTSS showcase video")
    ap.add_argument("--manifest", default=None, help="JSON manifest specifying 30s hotzone clips & triple telemetry dirs")
    ap.add_argument("--out", default=str(REPO_ROOT / "bench" / "videos" / "prbf2_hotzone_showcase_1440p60.mp4"))
    ap.add_argument("--title", default=None, help="Optional intro slate title override")
    ap.add_argument("--audio", default=None, help="Optional soundtrack audio file (mp3/wav/flac) to mux")
    ap.add_argument("--audio-volume", type=float, default=0.85, help="Soundtrack volume multiplier (default 0.85)")
    ap.add_argument("--encoder", choices=("nvenc", "x264"), default="nvenc", help="FFmpeg video encoder (default nvenc)")
    ap.add_argument("--crf", type=int, default=15, help="CQ (nvenc) or CRF (x264) quality")
    ap.add_argument("--preset", default="p7", help="Encoder preset (p1-p7 for nvenc, slow/medium/fast for x264)")
    ap.add_argument("--right-graph", choices=("fps", "cpu", "dc"), default="fps", help="Secondary right-hand graph metric")
    ap.add_argument("--preview-dir", default=None, help="Render preliminary 1440p PNG test frames instead of MP4")
    ap.add_argument("--bg-image", default=None, help="Optional background image override for preview frame")
    args = ap.parse_args()

    if args.preview_dir:
        return render_design_previews(
            Path(args.preview_dir),
            right_graph=args.right_graph,
            bg_image=Path(args.bg_image) if args.bg_image else None,
        )

    if not args.manifest:
        print("Error: --manifest is required for video rendering (or pass --preview-dir).", file=sys.stderr)
        return 2

    segments, outro_rows, manifest_data = load_manifest(Path(args.manifest))
    intro_title = args.title or manifest_data.get("intro_title", "IMPROVED MT + FIXES SHOWCASE")
    intro_subtitle = manifest_data.get(
        "intro_subtitle",
        "30-Second 100-Player Battle Flyovers  ·  1440p60 High  ·  3-Way Split Comparison",
    )
    out_path = Path(args.out).expanduser().resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    intro_n = 180
    trans_n = 96
    outro_n = 390
    total_expected_frames = intro_n + sum(trans_n + int(round(s.duration_sec * FPS)) for s in segments) + outro_n
    total_expected_sec = total_expected_frames / float(FPS)

    if args.encoder == "nvenc":
        vcodec_args = [
            "-c:v", "h264_nvenc",
            "-preset", args.preset if args.preset.startswith("p") else "p7",
            "-tune", "hq",
            "-rc", "vbr",
            "-cq", str(args.crf),
            "-b:v", "0",
            "-multipass", "fullres",
            "-spatial-aq", "1",
            "-temporal-aq", "1",
            "-rc-lookahead", "32",
            "-bf", "3",
        ]
    else:
        vcodec_args = [
            "-c:v", "libx264",
            "-crf", str(args.crf),
            "-preset", args.preset if not args.preset.startswith("p") else "medium",
        ]

    audio_input_args: list[str] = []
    audio_map_args: list[str] = []
    audio_path_str = args.audio or manifest_data.get("audio")
    if audio_path_str:
        audio_path = Path(audio_path_str).expanduser().resolve()
        audio_dur = probe_audio_duration(audio_path)
        gap = total_expected_sec - audio_dur
        if gap > 12.0:
            audio_input_args = ["-stream_loop", "-1", "-i", str(audio_path)]
            fade_out_st = max(0.0, total_expected_sec - 4.0)
            af = f"volume={args.audio_volume:.3f},afade=t=in:st=0:d=1.5,afade=t=out:st={fade_out_st:.2f}:d=3.5"
        elif gap > 0.5:
            delay_ms = int(round(min(2.0, gap * 0.4) * 1000.0))
            fade_out_st = max(0.0, (delay_ms / 1000.0) + audio_dur - 4.0)
            audio_input_args = ["-i", str(audio_path)]
            af = (
                f"volume={args.audio_volume:.3f},"
                f"adelay={delay_ms}|{delay_ms},"
                f"afade=t=in:st={delay_ms / 1000.0:.2f}:d=1.5,"
                f"afade=t=out:st={fade_out_st:.2f}:d=3.5,"
                f"apad"
            )
        else:
            audio_input_args = ["-i", str(audio_path)]
            fade_out_st = max(0.0, total_expected_sec - 4.0)
            af = f"volume={args.audio_volume:.3f},afade=t=in:st=0:d=1.5,afade=t=out:st={fade_out_st:.2f}:d=3.5"
        audio_map_args = [
            "-map", "0:v:0",
            "-map", "1:a:0",
            "-af", af,
            "-c:a", "aac",
            "-b:a", "192k",
            "-shortest",
        ]

    enc_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
        "-f", "rawvideo",
        "-pix_fmt", "bgr0",
        "-s", f"{W}x{H}",
        "-r", str(FPS),
        "-i", "-",
        *audio_input_args,
        *vcodec_args,
        "-pix_fmt", "yuv420p",
        *audio_map_args,
        "-movflags", "+faststart",
        str(out_path),
    ]
    print(f"[showcase] Encoding -> {out_path} ({W}x{H} @ {FPS}fps, {args.encoder} q={args.crf}, preset {args.preset})")
    enc = subprocess.Popen(enc_cmd, stdin=subprocess.PIPE)
    assert enc.stdin is not None

    frame_buf = np.zeros((H, W, 4), dtype=np.uint8)
    nbytes = W * H * 4
    total_written = 0

    def write_frame() -> None:
        nonlocal total_written
        enc.stdin.write(frame_buf.data)
        total_written += 1

    try:
        # 1. Intro slate (3.0s = 180 frames)
        for i in range(intro_n):
            fade = min(1.0, i / 18.0, (intro_n - 1 - i) / 18.0)
            render_intro_slate(
                frame_buf,
                eyebrow="PROJECT REALITY: BF2  ·  REFRACTOR 2 ENGINE",
                title=intro_title,
                subtitle=intro_subtitle,
                tiers=[
                    ("RETAIL", "Unmodified retail engine & map assets", C_RETAIL),
                    ("RETAIL + MT", "Multithreaded renderer + engine fixes", C_RETAIL_MT),
                    ("OPTI + MT", "Offline asset optimization + MT + fixes", C_OPTI_MT),
                ],
                footer="100% retail PRBF2.exe compatible  ·  zero-overlay benchmark telemetry  ·  in-engine HUD hidden",
                fade=fade,
            )
            write_frame()

        # 2. 3-way split hotzone flyover segments
        for seg_idx, spec in enumerate(segments):
            for i in range(trans_n):
                fade = min(1.0, i / 16.0, (trans_n - 1 - i) / 16.0)
                render_intro_slate(
                    frame_buf,
                    eyebrow=f"HOTZONE {seg_idx + 1:02d} / {len(segments):02d}  ·  {spec.layer_tag}",
                    title=spec.title,
                    subtitle=spec.transition_sub,
                    tiers=[],
                    footer=f"{spec.duration_sec:.0f}s 1440p60 3-way split  ·  LEFT: Retail  ·  CENTER: Retail + MT  ·  RIGHT: Opti + MT",
                    fade=fade,
                )
                write_frame()

            n_seg_frames = int(round(spec.duration_sec * FPS))
            t_ret = load_telemetry(spec.retail_dir)
            t_mt = load_telemetry(spec.retail_mt_dir)
            t_opt = load_telemetry(spec.opti_mt_dir)
            d_ret = resample_to_video_fps(t_ret, n_seg_frames, vid_fps=float(FPS))
            d_mt = resample_to_video_fps(t_mt, n_seg_frames, vid_fps=float(FPS))
            d_opt = resample_to_video_fps(t_opt, n_seg_frames, vid_fps=float(FPS))

            r_ret = open_video_reader(spec.retail_mp4, skip_frames=spec.retail_offset)
            same_mt = (spec.retail_mt_mp4 == spec.retail_mp4 and spec.retail_mt_offset == spec.retail_offset)
            r_mt = None if same_mt else open_video_reader(spec.retail_mt_mp4, skip_frames=spec.retail_mt_offset)
            r_opt = open_video_reader(spec.opti_mt_mp4, skip_frames=spec.opti_mt_offset)
            try:
                seg_frames = 0
                for f_idx in range(n_seg_frames):
                    raw_r = read_raw_frame(r_ret, nbytes)
                    raw_o = read_raw_frame(r_opt, nbytes)
                    raw_m = raw_r if r_mt is None else read_raw_frame(r_mt, nbytes)
                    if raw_r is None or raw_m is None or raw_o is None:
                        break
                    arr_r = np.frombuffer(raw_r, dtype=np.uint8).reshape((H, W, 4))
                    arr_m = np.frombuffer(raw_m, dtype=np.uint8).reshape((H, W, 4))
                    arr_o = np.frombuffer(raw_o, dtype=np.uint8).reshape((H, W, 4))
                    fade = min(1.0, f_idx / 20.0, (n_seg_frames - 1 - f_idx) / 20.0)
                    composite_3way_frame(
                        frame_buf,
                        retail_frame=arr_r,
                        mt_frame=arr_m,
                        opti_frame=arr_o,
                        retail_data=d_ret,
                        mt_data=d_mt,
                        opti_data=d_opt,
                        retail_track=t_ret,
                        mt_track=t_mt,
                        opti_track=t_opt,
                        frame_idx=f_idx,
                        total_frames=n_seg_frames,
                        spec=spec,
                        right_graph=args.right_graph,
                        fade=fade,
                    )
                    write_frame()
                    seg_frames += 1
                    if seg_frames % 300 == 0:
                        print(f"[showcase] {spec.map_id}: {seg_frames}/{n_seg_frames} frames composited", flush=True)
                print(f"[showcase] {spec.map_id}: finished {seg_frames} frames", flush=True)
            finally:
                for p in (r_ret, r_mt, r_opt):
                    if p is not None:
                        if p.stdout:
                            p.stdout.close()
                        p.wait()

        # 3. Outro summary (6.5s = 390 frames)
        for i in range(outro_n):
            fade = min(1.0, i / 20.0, (outro_n - 1 - i) / 24.0)
            render_outro_frame(frame_buf, outro_rows, progress=i / float(outro_n - 1), fade=fade)
            write_frame()
    finally:
        enc.stdin.close()
        rc = enc.wait()

    if rc != 0:
        print(f"[showcase] ffmpeg exited with code {rc}", file=sys.stderr)
        return rc
    dur = total_written / float(FPS)
    mb = out_path.stat().st_size / (1024.0 * 1024.0)
    print(f"[showcase] Done! {out_path} ({total_written} frames, {dur:.1f}s, {mb:.1f} MB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
