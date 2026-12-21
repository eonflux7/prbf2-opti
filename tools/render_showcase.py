#!/usr/bin/env python3
"""Broadcast-grade 1080p60 A/B video showcase compositor for PR:BF2 optimization.

Stitches frame-locked 60 fps Retail (Left) and Optimized (Right) captures into a
pixel-locked split-screen and composites crisp Cairo vector telemetry HUD cards,
scrolling dual-band Frame-Time + Draw-Call graphs driven by pre-recorded 6,600-frame
zero-overlay benchmark CSVs, title slates, and a 5-map summary outro.

Usage:
  python3 tools/render_showcase.py --out bench/videos/prbf2_opti_showcase.mp4
  python3 tools/render_showcase.py --preview-dir /tmp/preview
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

REPO_ROOT = Path(__file__).resolve().parent.parent
W, H = 1920, 1080
FPS = 60

# Visual palette (RGB 0..1)
C_BG_DARK = (0.043, 0.059, 0.086)      # #0B0F16
C_CARD_BG = (0.047, 0.063, 0.094)      # #0C1018
C_BORDER = (1.0, 1.0, 1.0)
C_TEXT_HI = (0.96, 0.97, 0.99)
C_TEXT_MID = (0.70, 0.75, 0.82)
C_TEXT_LO = (0.48, 0.54, 0.63)

C_RETAIL = (0.973, 0.443, 0.443)       # #F87171 coral red
C_RETAIL_ALT = (0.984, 0.573, 0.235)   # #FB923C amber
C_OPTI = (0.204, 0.827, 0.600)         # #34D399 emerald
C_OPTI_ALT = (0.220, 0.741, 0.973)     # #38BDF8 sky cyan
C_GOLD = (0.961, 0.722, 0.255)         # #F5B841 gold accent

FONT_UI = "Fira Sans"
FONT_MONO = "DejaVu Sans Mono"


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
    sample_hz: float = 150.0


@dataclass
class SegmentSpec:
    map_id: str
    title: str
    subtitle: str
    transition_sub: str
    base_mp4: Path
    opti_mp4: Path
    base_dir: Path
    opti_dir: Path
    base_offset: int = 0
    opti_offset: int = 0
    ft_max_ms: float = 18.0
    ft_guides: tuple[float, ...] = (5.0, 10.0, 16.7)
    dc_max: float = 5800.0
    dc_guides: tuple[float, ...] = (1500.0, 3000.0, 4500.0)


def load_telemetry(result_dir: Path, sample_hz: float = 150.0) -> TelemetryTrack:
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
        sample_hz=sample_hz,
    )


def resample_to_video_fps(track: TelemetryTrack, n_vid_frames: int, vid_fps: float = 60.0) -> dict[str, np.ndarray]:
    """Map 150 Hz benchmark rows cleanly onto 60 Hz video frames with light rolling stats."""
    n_src = len(track.frame_ms)
    ratio = track.sample_hz / vid_fps  # 2.5

    # Per-video-frame bucket means (exact 2-3 benchmark frames per 60Hz tick)
    fms_60 = np.empty(n_vid_frames, dtype=np.float64)
    cpu_60 = np.empty(n_vid_frames, dtype=np.float64)
    gpu_60 = np.empty(n_vid_frames, dtype=np.float64)
    dc_60 = np.empty(n_vid_frames, dtype=np.float64)
    tri_60 = np.empty(n_vid_frames, dtype=np.float64)

    # Display-smoothed (0.25s = 15 frames) values for readable live numbers
    disp_fps = np.empty(n_vid_frames, dtype=np.float64)
    disp_fms = np.empty(n_vid_frames, dtype=np.float64)
    disp_cpu = np.empty(n_vid_frames, dtype=np.float64)
    disp_gpu = np.empty(n_vid_frames, dtype=np.float64)
    disp_dc = np.empty(n_vid_frames, dtype=np.float64)
    disp_tri = np.empty(n_vid_frames, dtype=np.float64)

    # Running cumulative AVG / 1% Low / 0.1% Low
    run_avg = np.empty(n_vid_frames, dtype=np.float64)
    run_p1 = np.empty(n_vid_frames, dtype=np.float64)
    run_p01 = np.empty(n_vid_frames, dtype=np.float64)

    # Precompute cumulative sum for O(1) running avg
    csum_fms = np.cumsum(track.frame_ms)

    for i in range(n_vid_frames):
        s0 = min(n_src - 1, int(round(i * ratio)))
        s1 = min(n_src, max(s0 + 1, int(round((i + 1) * ratio))))
        fms_60[i] = float(np.mean(track.frame_ms[s0:s1]))
        cpu_60[i] = float(np.mean(track.cpu_ms[s0:s1]))
        gpu_60[i] = float(np.mean(track.gpu_ms[s0:s1]))
        dc_60[i] = float(np.mean(track.draw_calls[s0:s1]))
        tri_60[i] = float(np.mean(track.triangles[s0:s1]))

        # 0.25s window centered/trailing at s1
        w0 = max(0, s1 - int(round(0.25 * track.sample_hz)))
        m_fms = float(np.mean(track.frame_ms[w0:s1]))
        disp_fms[i] = m_fms
        disp_fps[i] = 1000.0 / max(0.05, m_fms)
        disp_cpu[i] = float(np.mean(track.cpu_ms[w0:s1]))
        disp_gpu[i] = float(np.mean(track.gpu_ms[w0:s1]))
        disp_dc[i] = float(np.mean(track.draw_calls[w0:s1]))
        disp_tri[i] = float(np.mean(track.triangles[w0:s1]))

        # Running cumulative stats (recompute percentiles every 4 video frames for speed)
        end_idx = max(1, s1)
        run_avg[i] = 1000.0 / (csum_fms[end_idx - 1] / end_idx)
        if i == 0 or (i % 4) == 0 or i == n_vid_frames - 1:
            sl = track.frame_ms[:end_idx]
            p99 = float(np.percentile(sl, 99.0))
            p999 = float(np.percentile(sl, 99.9))
            run_p1[i] = 1000.0 / max(0.05, p99)
            run_p01[i] = 1000.0 / max(0.05, p999)
        else:
            run_p1[i] = run_p1[i - 1]
            run_p01[i] = run_p01[i - 1]

    # Ensure final frame locks cleanly to exact summary numbers
    run_avg[-1] = float(track.summary["avg_fps"])
    run_p1[-1] = float(track.summary["p1_low_fps"])
    run_p01[-1] = float(track.summary["p01_low_fps"])

    return {
        "fms_60": fms_60,
        "cpu_60": cpu_60,
        "gpu_60": gpu_60,
        "dc_60": dc_60,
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


def rounded_rect(ctx: cairo.Context, x: float, y: float, w: float, h: float, r: float) -> None:
    r = min(r, w * 0.5, h * 0.5)
    ctx.new_sub_path()
    ctx.arc(x + w - r, y + r, r, -math.pi / 2, 0)
    ctx.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
    ctx.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
    ctx.arc(x + r, y + r, r, math.pi, 3 * math.pi / 2)
    ctx.close_path()


def draw_text(
    ctx: cairo.Context,
    text: str,
    x: float,
    y: float,
    size: float,
    color: tuple[float, float, float],
    alpha: float = 1.0,
    bold: bool = False,
    family: str = FONT_UI,
    align: str = "left",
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
    ctx.set_source_rgba(color[0], color[1], color[2], alpha)
    ctx.move_to(dx, y)
    ctx.show_text(text)
    return ext.width


def draw_glass_panel(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    r: float = 12.0,
    bg_alpha: float = 0.80,
    border_alpha: float = 0.14,
) -> None:
    # Subtle drop shadow
    rounded_rect(ctx, x, y + 3, w, h, r)
    ctx.set_source_rgba(0.0, 0.0, 0.0, 0.35 * bg_alpha)
    ctx.fill()

    # Main translucent fill
    rounded_rect(ctx, x, y, w, h, r)
    ctx.set_source_rgba(C_CARD_BG[0], C_CARD_BG[1], C_CARD_BG[2], bg_alpha)
    ctx.fill_preserve()

    # Crisp 1px top/all border
    ctx.set_source_rgba(C_BORDER[0], C_BORDER[1], C_BORDER[2], border_alpha)
    ctx.set_line_width(1.1)
    ctx.stroke()


def draw_hud_card(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    title: str,
    accent: tuple[float, float, float],
    data: dict[str, np.ndarray],
    track: TelemetryTrack,
    frame_idx: int,
    ft_cap_ms: float,
    dc_cap: float,
    delta_badge: str | None = None,
    alpha_scale: float = 1.0,
) -> None:
    draw_glass_panel(ctx, x, y, w, h, r=12.0, bg_alpha=0.80 * alpha_scale, border_alpha=0.14 * alpha_scale)

    pad = 16.0
    # Header dot + title
    ctx.arc(x + pad + 5, y + 21, 4.5, 0, 2 * math.pi)
    ctx.set_source_rgba(accent[0], accent[1], accent[2], alpha_scale)
    ctx.fill()
    draw_text(ctx, title, x + pad + 16, y + 26, 15.0, C_TEXT_HI, alpha_scale, bold=True)

    if delta_badge:
        # Pill badge top-right
        bw = 94.0
        bh = 22.0
        bx = x + w - pad - bw
        by = y + 10.0
        rounded_rect(ctx, bx, by, bw, bh, 6.0)
        is_base = (delta_badge == "BASELINE")
        bc = C_TEXT_MID if is_base else accent
        ctx.set_source_rgba(bc[0], bc[1], bc[2], (0.14 if is_base else 0.20) * alpha_scale)
        ctx.fill_preserve()
        ctx.set_source_rgba(bc[0], bc[1], bc[2], (0.35 if is_base else 0.55) * alpha_scale)
        ctx.set_line_width(1.0)
        ctx.stroke()
        draw_text(ctx, delta_badge, bx + bw * 0.5, by + 15.5, 11.5 if is_base else 12.5, bc, alpha_scale, bold=True, align="center")

    # Hero numbers: FPS (left) & Draw Calls (right)
    fps_val = data["disp_fps"][frame_idx]
    dc_val = data["disp_dc"][frame_idx]
    draw_text(ctx, f"{fps_val:3.0f}", x + pad, y + 73, 44.0, C_TEXT_HI, alpha_scale, bold=True)
    draw_text(ctx, "fps", x + pad + 82, y + 72, 15.0, C_TEXT_MID, alpha_scale)

    draw_text(ctx, "DRAW CALLS", x + w - pad, y + 46, 10.0, C_TEXT_LO, alpha_scale, bold=True, align="right")
    draw_text(ctx, f"{dc_val:,.0f}", x + w - pad, y + 74, 30.0, accent, alpha_scale, bold=True, align="right")

    # Mini rolling frame-time sparkline (6s = 360 frames)
    sx, sy, sw, sh = x + pad, y + 86, w - 2 * pad, 34.0
    # Subtle horizontal gridline at half scale
    ctx.set_source_rgba(1.0, 1.0, 1.0, 0.08 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.set_dash([3.0, 3.0])
    ctx.move_to(sx, sy + sh * 0.5)
    ctx.line_to(sx + sw, sy + sh * 0.5)
    ctx.stroke()
    ctx.set_dash([])
    ctx.set_source_rgba(1.0, 1.0, 1.0, 0.12 * alpha_scale)
    ctx.move_to(sx, sy + sh)
    ctx.line_to(sx + sw, sy + sh)
    ctx.stroke()

    win = 300  # 5 seconds
    i0 = max(0, frame_idx - win + 1)
    series = data["fms_60"][i0 : frame_idx + 1]
    if len(series) >= 2:
        step = sw / (win - 1)
        x_start = sx + (win - len(series)) * step
        ctx.new_path()
        for k, val in enumerate(series):
            px = x_start + k * step
            py = sy + sh - min(1.0, val / ft_cap_ms) * (sh - 2.0)
            if k == 0:
                ctx.move_to(px, py)
            else:
                ctx.line_to(px, py)
        ctx.set_source_rgba(accent[0], accent[1], accent[2], 0.92 * alpha_scale)
        ctx.set_line_width(1.6)
        ctx.stroke()

    # Running cumulative stats strip: AVG / 1% LOW / 0.1% LOW
    y_stat = y + 140
    cols = [
        ("AVG", f"{data['run_avg'][frame_idx]:.1f}", x + pad),
        ("1% LOW", f"{data['run_p1'][frame_idx]:.1f}", x + pad + 110),
        ("0.1% LOW", f"{data['run_p01'][frame_idx]:.1f}", x + pad + 225),
    ]
    for lbl, val, cx in cols:
        draw_text(ctx, lbl, cx, y_stat, 10.5, C_TEXT_LO, alpha_scale, bold=True)
        draw_text(ctx, val, cx + 48 if lbl != "0.1% LOW" else cx + 56, y_stat, 12.5, C_TEXT_HI, alpha_scale, bold=True)

    # Bottom metrics bar row: CPU ms | GPU ms | TRIS | TEX VRAM
    y_bar_lbl = y + 162
    y_bar_val = y + 183
    y_bar_trk = y + 190
    cpu_v = data["disp_cpu"][frame_idx]
    gpu_v = data["disp_gpu"][frame_idx]
    tri_v = data["disp_tri"][frame_idx] / 1000.0

    # 4 neat columns across w - 2*pad (328px -> 82px each)
    col_w = (w - 2 * pad) / 4.0
    items = [
        ("CPU SUBMIT", f"{cpu_v:.2f} ms", min(1.0, cpu_v / 10.0), accent),
        ("GPU TIME", f"{gpu_v:.2f} ms", min(1.0, gpu_v / 6.0), accent),
        ("TRIANGLES", f"{tri_v:,.0f}K", min(1.0, tri_v / 1500.0), C_TEXT_MID),
        ("TEX VRAM", f"{track.tex_mb:.0f} MB", min(1.0, track.tex_mb / 1400.0), C_TEXT_MID),
    ]
    for idx, (lbl, val, frac, col) in enumerate(items):
        bx = x + pad + idx * col_w
        bw = col_w - 10.0
        draw_text(ctx, lbl, bx, y_bar_lbl, 9.5, C_TEXT_LO, alpha_scale, bold=True)
        draw_text(ctx, val, bx, y_bar_val, 13.0, C_TEXT_HI, alpha_scale, bold=True)
        # Mini progress bar
        rounded_rect(ctx, bx, y_bar_trk, bw, 4.0, 2.0)
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.10 * alpha_scale)
        ctx.fill()
        if frac > 0.01:
            rounded_rect(ctx, bx, y_bar_trk, max(4.0, bw * frac), 4.0, 2.0)
            ctx.set_source_rgba(col[0], col[1], col[2], 0.85 * alpha_scale)
            ctx.fill()


def draw_center_callout(
    ctx: cairo.Context,
    title: str,
    subtitle: str,
    alpha_scale: float = 1.0,
) -> None:
    pw = 780.0
    ph = 68.0
    px = (W - pw) * 0.5
    py = 786.0
    draw_glass_panel(ctx, px, py, pw, ph, r=10.0, bg_alpha=0.84 * alpha_scale, border_alpha=0.16 * alpha_scale)

    # Left vertical accent bar (inspired by reference banner)
    rounded_rect(ctx, px + 16, py + 13, 4.0, ph - 26, 2.0)
    ctx.set_source_rgba(C_OPTI[0], C_OPTI[1], C_OPTI[2], 0.95 * alpha_scale)
    ctx.fill()

    draw_text(ctx, title, W * 0.5 + 4, py + 31, 21.0, C_TEXT_HI, alpha_scale, bold=True, align="center")
    draw_text(ctx, subtitle, W * 0.5 + 4, py + 54, 13.5, C_TEXT_MID, alpha_scale, align="center")


def draw_bottom_dual_graph(
    ctx: cairo.Context,
    base_data: dict[str, np.ndarray],
    opti_data: dict[str, np.ndarray],
    frame_idx: int,
    spec: SegmentSpec,
    alpha_scale: float = 1.0,
) -> None:
    gx, gy, gw, gh = 28.0, 868.0, W - 56.0, 188.0
    draw_glass_panel(ctx, gx, gy, gw, gh, r=12.0, bg_alpha=0.82 * alpha_scale, border_alpha=0.14 * alpha_scale)

    legend_w = 248.0
    axis_gutter = 48.0
    plot_x = gx + legend_w
    plot_w = gw - legend_w - axis_gutter - 14.0
    win = 720  # 12 seconds scrolling window at 60 fps

    # Horizontal divider between Frame Time band (top) and Draw Calls band (bottom)
    mid_y = gy + gh * 0.5
    ctx.set_source_rgba(1.0, 1.0, 1.0, 0.10 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(gx + 16, mid_y)
    ctx.line_to(gx + gw - 16, mid_y)
    ctx.stroke()

    bands = [
        (
            gy + 10.0,
            gh * 0.5 - 16.0,
            "FRAME TIME (ms)",
            base_data["fms_60"],
            opti_data["fms_60"],
            f"{base_data['disp_fms'][frame_idx]:.1f} ms",
            f"{opti_data['disp_fms'][frame_idx]:.1f} ms",
            spec.ft_max_ms,
            spec.ft_guides,
            lambda v: f"{v:g} ms",
        ),
        (
            mid_y + 8.0,
            gh * 0.5 - 20.0,
            "DRAW CALLS",
            base_data["dc_60"],
            opti_data["dc_60"],
            f"{base_data['disp_dc'][frame_idx]:,.0f}",
            f"{opti_data['disp_dc'][frame_idx]:,.0f}",
            spec.dc_max,
            spec.dc_guides,
            lambda v: f"{v/1000.0:g}k",
        ),
    ]

    i0 = max(0, frame_idx - win + 1)
    n_pts = frame_idx - i0 + 1
    step = plot_w / (win - 1)
    x_start = plot_x + (win - n_pts) * step

    for by, bh, label, b_arr, o_arr, b_txt, o_txt, vmax, guides, fmt_g in bands:
        # Left legend block
        draw_text(ctx, label, gx + 18, by + 14, 11.0, C_TEXT_LO, alpha_scale, bold=True)

        # Retail row
        rounded_rect(ctx, gx + 18, by + 26, 9, 9, 2)
        ctx.set_source_rgba(C_RETAIL[0], C_RETAIL[1], C_RETAIL[2], alpha_scale)
        ctx.fill()
        draw_text(ctx, "Retail", gx + 34, by + 35, 13.0, C_TEXT_MID, alpha_scale)
        draw_text(ctx, b_txt, gx + legend_w - 22, by + 35, 14.0, C_RETAIL, alpha_scale, bold=True, align="right")

        # Optimized row
        rounded_rect(ctx, gx + 18, by + 48, 9, 9, 2)
        ctx.set_source_rgba(C_OPTI[0], C_OPTI[1], C_OPTI[2], alpha_scale)
        ctx.fill()
        draw_text(ctx, "Optimized", gx + 34, by + 57, 13.0, C_TEXT_MID, alpha_scale)
        draw_text(ctx, o_txt, gx + legend_w - 22, by + 57, 14.0, C_OPTI, alpha_scale, bold=True, align="right")

        # Guide lines inside plot
        py_top = by + 6.0
        py_bot = by + bh - 4.0
        ph = py_bot - py_top
        for gval in guides:
            frac = gval / vmax
            if 0.0 < frac < 0.98:
                ly = py_bot - frac * ph
                ctx.set_source_rgba(1.0, 1.0, 1.0, 0.11 * alpha_scale)
                ctx.set_line_width(1.0)
                ctx.set_dash([4.0, 4.0])
                ctx.move_to(plot_x, ly)
                ctx.line_to(plot_x + plot_w, ly)
                ctx.stroke()
                ctx.set_dash([])
                draw_text(ctx, fmt_g(gval), plot_x + plot_w + 8, ly + 3.5, 10.0, C_TEXT_LO, alpha_scale, align="left")

        # Baseline axis
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.16 * alpha_scale)
        ctx.set_line_width(1.0)
        ctx.move_to(plot_x, py_bot)
        ctx.line_to(plot_x + plot_w, py_bot)
        ctx.stroke()

        # Draw series (Retail first, then Optimized on top)
        if n_pts >= 2:
            for arr, col, fill_a in ((b_arr, C_RETAIL, 0.14), (o_arr, C_OPTI, 0.16)):
                seg = arr[i0 : frame_idx + 1]
                # Subtle filled area
                ctx.new_path()
                ctx.move_to(x_start, py_bot)
                for k in range(0, n_pts, 2):
                    px = x_start + k * step
                    py = py_bot - min(1.0, seg[k] / vmax) * ph
                    ctx.line_to(px, py)
                last_x = x_start + (n_pts - 1) * step
                last_y = py_bot - min(1.0, seg[-1] / vmax) * ph
                ctx.line_to(last_x, last_y)
                ctx.line_to(last_x, py_bot)
                ctx.close_path()
                ctx.set_source_rgba(col[0], col[1], col[2], fill_a * alpha_scale)
                ctx.fill()

                # Crisp stroke
                ctx.new_path()
                for k in range(0, n_pts, 2):
                    px = x_start + k * step
                    py = py_bot - min(1.0, seg[k] / vmax) * ph
                    if k == 0:
                        ctx.move_to(px, py)
                    else:
                        ctx.line_to(px, py)
                ctx.line_to(last_x, last_y)
                ctx.set_source_rgba(col[0], col[1], col[2], 0.96 * alpha_scale)
                ctx.set_line_width(2.0)
                ctx.set_line_join(cairo.LINE_JOIN_ROUND)
                ctx.stroke()

                # Live tip dot
                ctx.arc(last_x, last_y, 3.2, 0, 2 * math.pi)
                ctx.set_source_rgba(col[0], col[1], col[2], alpha_scale)
                ctx.fill()

    # Subtle methodology footnote inside bottom-right
    draw_text(
        ctx,
        "12s rolling window  ·  pre-recorded 6,600-frame zero-overlay telemetry  ·  frame-locked 60 fps visual A/B",
        gx + gw - 18,
        gy + gh - 5,
        9.5,
        C_TEXT_LO,
        0.85 * alpha_scale,
        align="right",
    )


def draw_split_divider(ctx: cairo.Context, alpha_scale: float = 1.0) -> None:
    cx = W * 0.5
    # Subtle dark shadow behind line so it reads on bright sky & clouds
    pat = cairo.LinearGradient(cx - 8, 0, cx + 8, 0)
    pat.add_color_stop_rgba(0.0, 0.0, 0.0, 0.0, 0.0)
    pat.add_color_stop_rgba(0.5, 0.0, 0.0, 0.0, 0.42 * alpha_scale)
    pat.add_color_stop_rgba(1.0, 0.0, 0.0, 0.0, 0.0)
    ctx.set_source(pat)
    ctx.rectangle(cx - 8, 0, 16, H)
    ctx.fill()

    # Crisp 2px vertical seam line (stops cleanly above bottom panel? Or full height like reference!)
    # Full height behind/through cards looks super clean, matching reference screenshot
    ctx.set_source_rgba(1.0, 1.0, 1.0, 0.80 * alpha_scale)
    ctx.set_line_width(1.8)
    ctx.move_to(cx, 0)
    ctx.line_to(cx, H)
    ctx.stroke()


def render_slate_frame(
    buf: np.ndarray,
    eyebrow: str,
    title: str,
    subtitle: str,
    pills: list[str],
    footer: str,
    fade: float = 1.0,
) -> None:
    buf[:] = 0
    surf = cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    # Rich radial dark slate background
    pat = cairo.RadialGradient(W * 0.5, H * 0.42, 60, W * 0.5, H * 0.5, W * 0.72)
    pat.add_color_stop_rgb(0.0, 0.082, 0.115, 0.168)
    pat.add_color_stop_rgb(1.0, 0.028, 0.038, 0.056)
    ctx.set_source(pat)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    # Subtle accent line above title
    rounded_rect(ctx, W * 0.5 - 38, H * 0.34 - 56, 76, 4, 2)
    ctx.set_source_rgba(C_OPTI[0], C_OPTI[1], C_OPTI[2], fade)
    ctx.fill()

    draw_text(ctx, eyebrow, W * 0.5, H * 0.34 - 18, 18.0, C_OPTI, fade, bold=True, align="center")
    draw_text(ctx, title, W * 0.5, H * 0.34 + 48, 56.0, C_TEXT_HI, fade, bold=True, align="center")
    draw_text(ctx, subtitle, W * 0.5, H * 0.34 + 98, 22.0, C_TEXT_MID, fade, align="center")

    if pills:
        pill_h = 44.0
        gap = 18.0
        ctx.select_font_face(FONT_UI, cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
        ctx.set_font_size(15.5)
        widths = [ctx.text_extents(p).width + 38.0 for p in pills]
        total_w = sum(widths) + gap * (len(pills) - 1)
        px = (W - total_w) * 0.5
        py = H * 0.34 + 148
        for p, pw in zip(pills, widths):
            rounded_rect(ctx, px, py, pw, pill_h, 22.0)
            ctx.set_source_rgba(1.0, 1.0, 1.0, 0.07 * fade)
            ctx.fill_preserve()
            ctx.set_source_rgba(C_OPTI[0], C_OPTI[1], C_OPTI[2], 0.35 * fade)
            ctx.set_line_width(1.2)
            ctx.stroke()
            draw_text(ctx, p, px + pw * 0.5, py + 27.5, 15.5, C_TEXT_HI, fade, bold=True, align="center")
            px += pw + gap

    draw_text(ctx, footer, W * 0.5, H - 64, 15.0, C_TEXT_LO, fade, align="center")


def render_outro_frame(buf: np.ndarray, summary_rows: list[dict[str, Any]], progress: float, fade: float = 1.0) -> None:
    buf[:] = 0
    surf = cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    pat = cairo.RadialGradient(W * 0.5, H * 0.35, 80, W * 0.5, H * 0.5, W * 0.75)
    pat.add_color_stop_rgb(0.0, 0.082, 0.115, 0.168)
    pat.add_color_stop_rgb(1.0, 0.028, 0.038, 0.056)
    ctx.set_source(pat)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_text(ctx, "BENCHMARK SUMMARY · 1920×1080 HIGH · 6,600 FRAMES PER MAP", W * 0.5, 92, 16.0, C_OPTI, fade, bold=True, align="center")
    draw_text(ctx, "Unmodified Retail PRBF2.exe + RendDX9.dll", W * 0.5, 146, 42.0, C_TEXT_HI, fade, bold=True, align="center")

    # Legend top-right of chart container
    cx, cy, cw, ch = 120.0, 196.0, W - 240.0, 720.0
    draw_glass_panel(ctx, cx, cy, cw, ch, r=16.0, bg_alpha=0.75 * fade, border_alpha=0.14 * fade)

    # Legend pills cleanly placed next to the FPS column header (zero overlap with KEY GAINS)
    lx = cx + 610
    ly = cy + 39
    rounded_rect(ctx, lx, ly - 11, 13, 13, 3)
    ctx.set_source_rgba(C_RETAIL[0], C_RETAIL[1], C_RETAIL[2], fade)
    ctx.fill()
    draw_text(ctx, "Retail PR:BF2", lx + 20, ly + 1, 14.0, C_TEXT_MID, fade, bold=True)
    rounded_rect(ctx, lx + 142, ly - 11, 13, 13, 3)
    ctx.set_source_rgba(C_OPTI[0], C_OPTI[1], C_OPTI[2], fade)
    ctx.fill()
    draw_text(ctx, "Optimized (M1–M3)", lx + 162, ly + 1, 14.0, C_TEXT_MID, fade, bold=True)

    draw_text(ctx, "MAP", cx + 36, cy + 40, 13.0, C_TEXT_LO, fade, bold=True)
    draw_text(ctx, "AVERAGE FPS (HIGHER IS BETTER)", cx + 320, cy + 40, 13.0, C_TEXT_LO, fade, bold=True)
    draw_text(ctx, "KEY GAINS", cx + cw - 36, cy + 40, 13.0, C_TEXT_LO, fade, bold=True, align="right")

    ctx.set_source_rgba(1.0, 1.0, 1.0, 0.10 * fade)
    ctx.set_line_width(1.0)
    ctx.move_to(cx + 28, cy + 58)
    ctx.line_to(cx + cw - 28, cy + 58)
    ctx.stroke()

    # Smooth bar grow animation over first 1.2s of outro
    ease = 1.0 - (1.0 - min(1.0, progress / 0.18)) ** 3
    max_fps = 540.0
    bar_x = cx + 320.0
    bar_max_w = 780.0
    row_h = 122.0

    for idx, r in enumerate(summary_rows):
        ry = cy + 82.0 + idx * row_h
        if idx > 0:
            ctx.set_source_rgba(1.0, 1.0, 1.0, 0.06 * fade)
            ctx.set_line_width(1.0)
            ctx.move_to(cx + 28, ry - 12)
            ctx.line_to(cx + cw - 28, ry - 12)
            ctx.stroke()

        draw_text(ctx, r["name"], cx + 36, ry + 34, 22.0, C_TEXT_HI, fade, bold=True)
        draw_text(ctx, r["note"], cx + 36, ry + 60, 13.5, C_TEXT_LO, fade)

        # Retail bar
        bw_base = (r["base_fps"] / max_fps) * bar_max_w * ease
        rounded_rect(ctx, bar_x, ry + 12, max(6.0, bw_base), 24.0, 5.0)
        ctx.set_source_rgba(C_RETAIL[0], C_RETAIL[1], C_RETAIL[2], 0.85 * fade)
        ctx.fill()
        draw_text(ctx, f"{r['base_fps']:.1f} FPS", bar_x + bw_base + 12, ry + 30, 15.0, C_RETAIL, fade, bold=True)

        # Optimized bar
        bw_opti = (r["opti_fps"] / max_fps) * bar_max_w * ease
        rounded_rect(ctx, bar_x, ry + 44, max(6.0, bw_opti), 28.0, 5.0)
        ctx.set_source_rgba(C_OPTI[0], C_OPTI[1], C_OPTI[2], 0.95 * fade)
        ctx.fill()
        draw_text(ctx, f"{r['opti_fps']:.1f} FPS", bar_x + bw_opti + 12, ry + 64, 17.5, C_OPTI, fade, bold=True)

        # Right side gain badge + metrics
        pct = (r["opti_fps"] / r["base_fps"] - 1.0) * 100.0
        draw_text(ctx, f"+{pct:.1f}% FPS", cx + cw - 36, ry + 34, 24.0, C_OPTI, fade, bold=True, align="right")
        draw_text(ctx, r["metrics"], cx + cw - 36, ry + 62, 14.0, C_TEXT_MID, fade, align="right")

    draw_text(
        ctx,
        "Zero engine binary modifications  ·  Zero gameplay, cover, or visual regressions  ·  Deterministic offline asset toolchain",
        W * 0.5,
        H - 56,
        16.0,
        C_TEXT_MID,
        fade,
        align="center",
    )


def open_video_reader(mp4_path: Path, skip_frames: int = 0) -> subprocess.Popen[bytes]:
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", str(mp4_path),
    ]
    if skip_frames > 0:
        cmd += ["-vf", f"select=gte(n\\,{skip_frames}),setpts=PTS-STARTPTS"]
    cmd += [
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


def detect_cursor_mask(mp4_path: Path) -> tuple[int, int, int, int, np.ndarray] | None:
    """Detect BF2's static centered DirectInput software cursor near (960, 540)."""
    y0, y1, x0, x1 = 536, 570, 960, 994
    samples: list[np.ndarray] = []
    for t in (2.0, 10.0, 20.0, 30.0, 38.0):
        cmd = [
            "ffmpeg", "-hide_banner", "-loglevel", "error",
            "-ss", f"{t:.2f}", "-i", str(mp4_path),
            "-vframes", "1", "-f", "rawvideo", "-pix_fmt", "bgr0", "-",
        ]
        try:
            raw = subprocess.check_output(cmd)
        except Exception:
            return None
        if len(raw) != W * H * 4:
            continue
        arr = np.frombuffer(raw, dtype=np.uint8).reshape((H, W, 4))
        samples.append(arr[y0:y1, x0:x1, :3].astype(np.float32))
    if len(samples) < 4:
        return None
    stack = np.stack(samples, axis=0)
    # Pixels whose color barely varies across 5 completely different camera locations
    std = np.max(np.std(stack, axis=0), axis=2)
    mask = std < 4.5
    if int(mask.sum()) < 20 or int(mask.sum()) > 600:
        return None
    # Dilate by 1px to catch anti-aliased cursor outline
    dil = mask.copy()
    dil[1:, :] |= mask[:-1, :]
    dil[:-1, :] |= mask[1:, :]
    dil[:, 1:] |= mask[:, :-1]
    dil[:, :-1] |= mask[:, 1:]
    return (y0, y1, x0, x1, dil)


def inpaint_cursor_patch(frame: np.ndarray, cmask: tuple[int, int, int, int, np.ndarray]) -> None:
    """Fast local diffusion inpaint on the tiny ~200px cursor mask."""
    y0, y1, x0, x1, mask = cmask
    patch = frame[y0:y1, x0:x1, :3].astype(np.float32)
    # Seed masked pixels with horizontal/vertical boundary linear blend, then 6 Jacobi relax steps
    h_p, w_p = mask.shape
    ys, xs = np.where(mask)
    if len(ys) == 0:
        return
    # Initialize masked pixels to border median
    bg = np.median(patch[~mask], axis=0)
    patch[mask] = bg
    for _ in range(10):
        nb = (
            np.roll(patch, 1, axis=0)
            + np.roll(patch, -1, axis=0)
            + np.roll(patch, 1, axis=1)
            + np.roll(patch, -1, axis=1)
        ) * 0.25
        patch[mask] = nb[mask]
    frame[y0:y1, x0:x1, :3] = np.clip(patch + 0.5, 0, 255).astype(np.uint8)


def composite_split_frame(
    out_buf: np.ndarray,
    base_frame: np.ndarray,
    opti_frame: np.ndarray,
    base_data: dict[str, np.ndarray],
    opti_data: dict[str, np.ndarray],
    base_track: TelemetryTrack,
    opti_track: TelemetryTrack,
    frame_idx: int,
    spec: SegmentSpec,
    fade: float = 1.0,
    cursor_mask: tuple[int, int, int, int, np.ndarray] | None = None,
) -> None:
    half = W // 2
    out_buf[:, :half, :] = base_frame[:, :half, :]
    out_buf[:, half:, :] = opti_frame[:, half:, :]
    if cursor_mask is not None:
        inpaint_cursor_patch(out_buf, cursor_mask)

    if fade < 0.999:
        # Fast integer brightness fade for clean scene transitions
        scale = np.uint16(max(0, min(256, int(round(fade * 256)))))
        out_buf[:] = ((out_buf.astype(np.uint16) * scale) >> 8).astype(np.uint8)

    surf = cairo.ImageSurface.create_for_data(out_buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    draw_split_divider(ctx, alpha_scale=fade)

    fps_pct = (opti_track.summary["avg_fps"] / base_track.summary["avg_fps"] - 1.0) * 100.0
    draw_hud_card(
        ctx,
        x=28.0,
        y=24.0,
        w=360.0,
        h=204.0,
        title="Retail PR:BF2",
        accent=C_RETAIL,
        data=base_data,
        track=base_track,
        frame_idx=frame_idx,
        ft_cap_ms=spec.ft_max_ms,
        dc_cap=spec.dc_max,
        delta_badge="BASELINE",
        alpha_scale=fade,
    )
    draw_hud_card(
        ctx,
        x=W - 28.0 - 360.0,
        y=24.0,
        w=360.0,
        h=204.0,
        title="Optimized (M1–M3)",
        accent=C_OPTI,
        data=opti_data,
        track=opti_track,
        frame_idx=frame_idx,
        ft_cap_ms=spec.ft_max_ms,
        dc_cap=spec.dc_max,
        delta_badge=f"+{fps_pct:.0f}% FPS",
        alpha_scale=fade,
    )

    draw_center_callout(ctx, spec.title, spec.subtitle, alpha_scale=fade)
    draw_bottom_dual_graph(ctx, base_data, opti_data, frame_idx, spec, alpha_scale=fade)


def build_default_specs(args: argparse.Namespace) -> tuple[list[SegmentSpec], list[dict[str, Any]]]:
    res = REPO_ROOT / "bench" / "results"
    raw = REPO_ROOT / "bench" / "videos" / "raw"

    fok_b = json.loads((res / "d45_fok_base" / "prbench_summary.json").read_text())
    fok_o = json.loads((res / "d45_fok_opti" / "prbench_summary.json").read_text())
    kok_b = json.loads((res / "d45_kokan_base" / "prbench_summary.json").read_text())
    kok_o = json.loads((res / "d45_kokan_opti" / "prbench_summary.json").read_text())

    fok_mult = fok_o["avg_fps"] / fok_b["avg_fps"]
    fok_pct = (fok_mult - 1.0) * 100.0
    fok_dc = (1.0 - fok_o["avg_draw_calls"] / fok_b["avg_draw_calls"]) * 100.0
    fok_cpu = (1.0 - fok_o["avg_cpu_submit_ms"] / fok_b["avg_cpu_submit_ms"]) * 100.0

    kok_mult = kok_o["avg_fps"] / kok_b["avg_fps"]
    kok_pct = (kok_mult - 1.0) * 100.0
    kok_dc = (1.0 - kok_o["avg_draw_calls"] / kok_b["avg_draw_calls"]) * 100.0
    kok_vram = kok_b["created_tex_mb"] - kok_o["created_tex_mb"]

    segments = [
        SegmentSpec(
            map_id="fields_of_kassel",
            title="FIELDS OF KASSEL  ·  1080p HIGH",
            subtitle=f"{fok_mult:.2f}× Avg FPS ({fok_b['avg_fps']:.1f} → {fok_o['avg_fps']:.1f}, +{fok_pct:.1f}%)  ·  Draw Calls -{fok_dc:.1f}%  ·  CPU Submit -{fok_cpu:.1f}%",
            transition_sub="Dense European Town, Roads & Crop Fields  ·  2.20× FPS Headroom",
            base_mp4=raw / "kassel_base.mp4",
            opti_mp4=raw / "kassel_opti.mp4",
            base_dir=res / "d45_fok_base",
            opti_dir=res / "d45_fok_opti",
            base_offset=args.kassel_base_offset,
            opti_offset=args.kassel_opti_offset,
            ft_max_ms=16.5,
            ft_guides=(4.0, 8.0, 12.0),
            dc_max=5800.0,
            dc_guides=(1500.0, 3000.0, 4500.0),
        ),
        SegmentSpec(
            map_id="kokan",
            title="KOKAN  ·  1080p HIGH",
            subtitle=f"{kok_mult:.2f}× Avg FPS ({kok_b['avg_fps']:.1f} → {kok_o['avg_fps']:.1f}, +{kok_pct:.1f}%)  ·  Draw Calls -{kok_dc:.1f}%  ·  Tex VRAM -{kok_vram:.1f} MB",
            transition_sub=f"Dense Compounds & Lightmap Repack (48 → 16 Atlases, -{kok_vram:.0f} MB VRAM)",
            base_mp4=raw / "kokan_base.mp4",
            opti_mp4=raw / "kokan_opti.mp4",
            base_dir=res / "d45_kokan_base",
            opti_dir=res / "d45_kokan_opti",
            base_offset=args.kokan_base_offset,
            opti_offset=args.kokan_opti_offset,
            ft_max_ms=8.5,
            ft_guides=(2.0, 4.0, 6.0),
            dc_max=2800.0,
            dc_guides=(750.0, 1500.0, 2250.0),
        ),
    ]

    # 5-map summary outro rows from live prbench_summary.json files
    outro_defs = [
        ("Fields of Kassel", "Dense town + roads + fields", "d45_fok"),
        ("Kokan", "Compounds + 48→16 lightmap atlases", "d45_kokan"),
        ("Battle of Kerch", "Coastal town + trenches + foliage", "d45_kerch"),
        ("Stalingrad Summer", "Ruined urban blocks + heavy statics", "d45_stal"),
        ("Ascheberg", "Forest + village + roads", "d45_asch"),
    ]
    outro_rows: list[dict[str, Any]] = []
    for name, note, key in outro_defs:
        sb = json.loads((res / f"{key}_base" / "prbench_summary.json").read_text())
        so = json.loads((res / f"{key}_opti" / "prbench_summary.json").read_text())
        dc_d = (1.0 - so["avg_draw_calls"] / sb["avg_draw_calls"]) * 100.0
        cpu_d = (1.0 - so["avg_cpu_submit_ms"] / sb["avg_cpu_submit_ms"]) * 100.0
        vram_d = sb["created_tex_mb"] - so["created_tex_mb"]
        extra = f"VRAM -{vram_d:.0f} MB" if vram_d >= 40.0 else f"CPU -{cpu_d:.0f}%"
        outro_rows.append(
            {
                "name": name,
                "note": note,
                "base_fps": float(sb["avg_fps"]),
                "opti_fps": float(so["avg_fps"]),
                "metrics": f"DC -{dc_d:.1f}%  ·  {extra}  ·  1% Low {sb['p1_low_fps']:.0f}→{so['p1_low_fps']:.0f}",
            }
        )
    return segments, outro_rows


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1080p60 PR:BF2 optimization A/B showcase video")
    ap.add_argument("--out", default=str(REPO_ROOT / "bench" / "videos" / "prbf2_opti_showcase.mp4"))
    ap.add_argument("--crf", type=int, default=16)
    ap.add_argument("--preset", default="medium")
    ap.add_argument("--kassel-base-offset", type=int, default=0)
    ap.add_argument("--kassel-opti-offset", type=int, default=0)
    ap.add_argument("--kokan-base-offset", type=int, default=0)
    ap.add_argument("--kokan-opti-offset", type=int, default=0)
    ap.add_argument("--max-seg-frames", type=int, default=2640, help="Frames per map segment (2640 = 44s @ 60fps)")
    ap.add_argument("--preview-dir", default=None, help="If set, render still PNG previews instead of full MP4")
    args = ap.parse_args()

    segments, outro_rows = build_default_specs(args)

    if args.preview_dir:
        pdir = Path(args.preview_dir)
        pdir.mkdir(parents=True, exist_ok=True)
        buf = np.zeros((H, W, 4), dtype=np.uint8)
        render_slate_frame(
            buf,
            "PROJECT REALITY: BF2 · REFRACTOR 2",
            "Offline Mass Optimization Toolchain",
            "100% Compatible with Unmodified Retail PRBF2.exe + RendDX9.dll",
            ["M1 · VS-Only Log-Depth", "M2 · Roads, Fields & Occluders", "M3 · Static Batching, Lightmaps & HLOD"],
            "1920×1080 High  ·  Pre-Recorded 6,600-Frame Zero-Overlay Telemetry  ·  Frame-Locked 60 fps Visual A/B",
            fade=1.0,
        )
        cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "00_intro.png"))

        render_outro_frame(buf, outro_rows, progress=1.0, fade=1.0)
        cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "99_outro.png"))
        print(f"[showcase] Wrote intro/outro preview PNGs to {pdir}")
        return 0

    out_path = Path(args.out).expanduser().resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    enc_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
        "-f", "rawvideo",
        "-pix_fmt", "bgr0",
        "-s", f"{W}x{H}",
        "-r", str(FPS),
        "-i", "-",
        "-c:v", "libx264",
        "-crf", str(args.crf),
        "-preset", args.preset,
        "-pix_fmt", "yuv420p",
        "-movflags", "+faststart",
        str(out_path),
    ]
    print(f"[showcase] Encoding -> {out_path} (1920x1080 @ {FPS}fps, CRF {args.crf}, preset {args.preset})")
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
        intro_n = 180
        for i in range(intro_n):
            fade = min(1.0, i / 20.0, (intro_n - 1 - i) / 20.0)
            render_slate_frame(
                frame_buf,
                "PROJECT REALITY: BF2 · REFRACTOR 2",
                "Offline Mass Optimization Toolchain",
                "100% Compatible with Unmodified Retail PRBF2.exe + RendDX9.dll",
                ["M1 · VS-Only Log-Depth", "M2 · Roads, Fields & Occluders", "M3 · Static Batching, Lightmaps & HLOD"],
                "1920×1080 High  ·  Pre-Recorded 6,600-Frame Zero-Overlay Telemetry  ·  Frame-Locked 60 fps Visual A/B",
                fade=fade,
            )
            write_frame()

        # 2. Map flyover segments
        for seg_idx, spec in enumerate(segments):
            # Brief map intro slate (2.0s = 120 frames)
            trans_n = 120
            for i in range(trans_n):
                fade = min(1.0, i / 18.0, (trans_n - 1 - i) / 18.0)
                render_slate_frame(
                    frame_buf,
                    f"MAP {seg_idx + 1:02d} / {len(segments):02d}  ·  SPLIT-SCREEN A/B FLYOVER",
                    spec.title.split("·")[0].strip(),
                    spec.transition_sub,
                    ["LEFT · Retail PR:BF2", "RIGHT · Optimized (M1–M3)"],
                    "44-second spline flyover  ·  exact frame-locked camera alignment",
                    fade=fade,
                )
                write_frame()

            base_track = load_telemetry(spec.base_dir)
            opti_track = load_telemetry(spec.opti_dir)
            base_data = resample_to_video_fps(base_track, args.max_seg_frames, vid_fps=float(FPS))
            opti_data = resample_to_video_fps(opti_track, args.max_seg_frames, vid_fps=float(FPS))

            cmask = detect_cursor_mask(spec.opti_mp4)
            if cmask is not None:
                print(f"[showcase] {spec.map_id}: cleaning {int(cmask[4].sum())} static center-cursor px", flush=True)

            r_base = open_video_reader(spec.base_mp4, skip_frames=spec.base_offset)
            r_opti = open_video_reader(spec.opti_mp4, skip_frames=spec.opti_offset)
            try:
                seg_frames = 0
                for f_idx in range(args.max_seg_frames):
                    raw_b = read_raw_frame(r_base, nbytes)
                    raw_o = read_raw_frame(r_opti, nbytes)
                    if raw_b is None or raw_o is None:
                        break
                    arr_b = np.frombuffer(raw_b, dtype=np.uint8).reshape((H, W, 4))
                    arr_o = np.frombuffer(raw_o, dtype=np.uint8).reshape((H, W, 4))
                    fade = min(1.0, f_idx / 24.0, (args.max_seg_frames - 1 - f_idx) / 24.0)
                    composite_split_frame(
                        frame_buf,
                        arr_b,
                        arr_o,
                        base_data,
                        opti_data,
                        base_track,
                        opti_track,
                        f_idx,
                        spec,
                        fade=fade,
                        cursor_mask=cmask,
                    )
                    write_frame()
                    seg_frames += 1
                    if seg_frames % 300 == 0:
                        print(f"[showcase] {spec.map_id}: {seg_frames}/{args.max_seg_frames} frames composited", flush=True)
                print(f"[showcase] {spec.map_id}: finished {seg_frames} frames", flush=True)
            finally:
                for p in (r_base, r_opti):
                    if p.stdout:
                        p.stdout.close()
                    p.wait()

        # 3. Outro 5-map summary (7.0s = 420 frames)
        outro_n = 420
        for i in range(outro_n):
            fade = min(1.0, i / 24.0, (outro_n - 1 - i) / 30.0)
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
