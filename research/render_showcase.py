#!/usr/bin/env python3
"""Broadcast-grade 1440p60 triple-comparison video showcase compositor for PR:BF2.

Composites 30-second 1440p60 hotzone battle flyovers with a Project Reality–themed
dark brushed-metallic + tactical blue Cairo vector telemetry HUD rendered in Iosevka:
  - Tier 01: RETAIL      (Stock PR:BF2 engine & assets)
  - Tier 02: RETAIL + MT (Multithreaded renderer + engine fixes on stock assets)
  - Tier 03: OPTI + MT   (Offline asset optimization + MT + engine fixes)

Features:
  - Native 2560×1440 @ 60 fps compositor (full-frame or optional A/B split-screen)
  - Chamfered brushed-gunmetal telemetry plates with specular top rims & PR blue brackets
  - Tabular Iosevka typography (zero horizontal jitter on live 60 fps counters)
  - 3-card top telemetry strip (Hero FPS, ms, AVG / 1% / 0.1% Low, CPU / GPU / DCs / Tris)
  - Integrated bottom dock with 30s timeline progress rail & side-by-side triple graphs
    (Live FPS + Frame Time ms, or configurable right graph: fps / cpu / dc)
  - Matching 1440p PR-themed intro title slate, map transition slates, and triple-bar outro

Usage:
  # Generate preliminary 1440p design preview frames (flyover + intro + outro):
  python3 research/render_showcase.py --preview-dir bench/videos/preview_v2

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

# ---------------------------------------------------------------------------
# Project Reality Dark Metallic + Tactical Blue Palette (RGB 0..1)
# ---------------------------------------------------------------------------
C_BG_ABYSS = (0.022, 0.030, 0.045)      # #06080C deep slate backdrop
C_METAL_TOP = (0.106, 0.145, 0.198)     # #1B2532 brushed gunmetal top highlight
C_METAL_MID = (0.059, 0.082, 0.118)     # #0F151E dark gunmetal chassis
C_METAL_BOT = (0.033, 0.047, 0.071)     # #080C12 obsidian steel base
C_WELL_BG = (0.020, 0.027, 0.043)       # #05070B recessed instrument well
C_WELL_EDGE = (0.196, 0.275, 0.376)     # #324660 etched steel hairline

C_BEVEL_HI = (0.660, 0.815, 0.965)      # #A8D0F6 top metallic specular glint
C_BEVEL_MID = (0.310, 0.420, 0.555)     # #4F6B8E outer machined steel edge

C_PR_BLUE = (0.231, 0.643, 1.000)       # #3BA4FF PR signature tactical blue
C_PR_BLUE_BRT = (0.435, 0.776, 1.000)   # #6FC6FF bright holo-blue highlight
C_PR_BLUE_DEEP = (0.114, 0.345, 0.608)  # #1D589B deep steel blue

C_TEXT_HI = (0.945, 0.965, 0.992)       # #F1F6FD crisp ice-white
C_TEXT_MID = (0.675, 0.760, 0.850)      # #ACC2D9 anodized silver-steel
C_TEXT_LO = (0.482, 0.576, 0.678)       # #7B93AD crisp tactical slate labels

# Triple-comparison data series (high-contrast, colorblind-friendly, PR-harmonious)
C_RETAIL = (0.894, 0.376, 0.333)        # #E46055 signal crimson-coral (stock baseline)
C_RETAIL_MT = (0.922, 0.706, 0.290)     # #EBB44A tactical military brass/gold (+MT)
C_OPTI_MT = C_PR_BLUE                   # #3BA4FF PR electric blue (hero Opti + MT)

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
    video_mp4: Path
    split_base_mp4: Path | None
    retail_dir: Path
    retail_mt_dir: Path
    opti_mt_dir: Path
    video_offset: int = 0
    split_base_offset: int = 0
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
    spike_dampen: float = 0.65,
    seed: int = 42,
) -> TelemetryTrack:
    """Create a realistic preview track from an actual recorded CSV waveform.

    Used ONLY by --preview-dir when triple 1440p runs have not been captured yet.
    """
    rng = np.random.default_rng(seed)
    med = float(np.median(base.frame_ms))
    dev = base.frame_ms - med
    new_fms = np.clip(med * fms_scale + dev * fms_scale * spike_dampen + rng.normal(0.0, 0.14 * fms_scale, len(base.frame_ms)), 1.5, 45.0)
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
    """Map benchmark CSV rows cleanly onto 60 Hz video frames with responsive rolling readouts."""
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
    smooth_src_win = max(4, int(round(0.28 * vid_fps * ratio)))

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
        if i == 0 or (i % 4) == 0 or i == n_vid_frames - 1:
            sl = track.frame_ms[:end_idx]
            p99 = float(np.percentile(sl, 99.0))
            p999 = float(np.percentile(sl, 99.9))
            run_p1[i] = 1000.0 / max(0.05, p99)
            run_p01[i] = 1000.0 / max(0.05, p999)
        else:
            run_p1[i] = run_p1[i - 1]
            run_p01[i] = run_p01[i - 1]

    run_avg[-1] = float(track.summary["avg_fps"])
    run_p1[-1] = float(track.summary["p1_low_fps"])
    run_p01[-1] = float(track.summary["p01_low_fps"])

    return {
        "fms_60": fms_60,
        "fps_60": fps_60,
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


# ---------------------------------------------------------------------------
# PR Dark Metallic + Chamfered Tactical Vector Primitives
# ---------------------------------------------------------------------------
def chamfered_rect(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    cut: float = 10.0,
    corners: tuple[bool, bool, bool, bool] = (True, True, True, True),
) -> None:
    """Precision 45-degree chamfered armor plate path (TL, TR, BR, BL)."""
    c_tl = min(cut, w * 0.45, h * 0.45) if corners[0] else 0.0
    c_tr = min(cut, w * 0.45, h * 0.45) if corners[1] else 0.0
    c_br = min(cut, w * 0.45, h * 0.45) if corners[2] else 0.0
    c_bl = min(cut, w * 0.45, h * 0.45) if corners[3] else 0.0

    ctx.new_sub_path()
    ctx.move_to(x + c_tl, y)
    ctx.line_to(x + w - c_tr, y)
    if c_tr > 0:
        ctx.line_to(x + w, y + c_tr)
    ctx.line_to(x + w, y + h - c_br)
    if c_br > 0:
        ctx.line_to(x + w - c_br, y + h)
    ctx.line_to(x + c_bl, y + h)
    if c_bl > 0:
        ctx.line_to(x, y + h - c_bl)
    ctx.line_to(x, y + c_tl)
    ctx.close_path()


def measure_text(
    ctx: cairo.Context,
    text: str,
    size: float,
    bold: bool = False,
    tracking: float = 0.0,
    family: str = FONT_FAMILY,
) -> float:
    ctx.select_font_face(
        family,
        cairo.FONT_SLANT_NORMAL,
        cairo.FONT_WEIGHT_BOLD if bold else cairo.FONT_WEIGHT_NORMAL,
    )
    ctx.set_font_size(size)
    if tracking == 0.0 or len(text) <= 1:
        return ctx.text_extents(text).x_advance
    total = 0.0
    for idx, ch in enumerate(text):
        total += ctx.text_extents(ch).x_advance
        if idx < len(text) - 1:
            total += tracking
    return total


def draw_text(
    ctx: cairo.Context,
    text: str,
    x: float,
    y: float,
    size: float,
    color: tuple[float, float, float],
    alpha: float = 1.0,
    bold: bool = False,
    italic: bool = False,
    align: str = "left",
    tracking: float = 0.0,
    shadow: bool = False,
    family: str = FONT_FAMILY,
) -> float:
    ctx.select_font_face(
        family,
        cairo.FONT_SLANT_ITALIC if italic else cairo.FONT_SLANT_NORMAL,
        cairo.FONT_WEIGHT_BOLD if bold else cairo.FONT_WEIGHT_NORMAL,
    )
    ctx.set_font_size(size)
    if tracking == 0.0 or len(text) <= 1:
        ext = ctx.text_extents(text)
        width = ext.width
        dx = x
        if align == "right":
            dx = x - ext.width - ext.x_bearing
        elif align == "center":
            dx = x - (ext.width * 0.5 + ext.x_bearing)
        if shadow:
            ctx.set_source_rgba(0.0, 0.0, 0.0, 0.62 * alpha)
            ctx.move_to(dx, y + max(1.2, size * 0.04))
            ctx.show_text(text)
        ctx.set_source_rgba(color[0], color[1], color[2], alpha)
        ctx.move_to(dx, y)
        ctx.show_text(text)
        return width

    advances = [ctx.text_extents(ch).x_advance for ch in text]
    total_w = sum(advances) + tracking * (len(text) - 1)
    dx = x
    if align == "right":
        dx = x - total_w
    elif align == "center":
        dx = x - total_w * 0.5

    if shadow:
        cur = dx
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.62 * alpha)
        sy = y + max(1.2, size * 0.04)
        for ch, adv in zip(text, advances):
            ctx.move_to(cur, sy)
            ctx.show_text(ch)
            cur += adv + tracking

    cur = dx
    ctx.set_source_rgba(color[0], color[1], color[2], alpha)
    for ch, adv in zip(text, advances):
        ctx.move_to(cur, y)
        ctx.show_text(ch)
        cur += adv + tracking
    return total_w


def draw_metallic_plate(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    cut: float = 11.0,
    bg_alpha: float = 0.89,
    accent: tuple[float, float, float] | None = None,
    accent_glow: float = 0.0,
    brackets: bool = False,
    bracket_color: tuple[float, float, float] = C_PR_BLUE,
    alpha_scale: float = 1.0,
) -> None:
    """Machined dark gunmetal panel with brushed sheen, specular top rim, and optional tactical accent."""
    a = alpha_scale

    # Layered ambient drop shadow
    for dy, spread, sa in ((6.0, 3.0, 0.28), (3.0, 1.0, 0.44)):
        chamfered_rect(ctx, x - spread * 0.5, y + dy, w + spread, h, cut + 1.0)
        ctx.set_source_rgba(0.0, 0.0, 0.0, sa * a)
        ctx.fill()

    # Main brushed-steel vertical gradient body
    chamfered_rect(ctx, x, y, w, h, cut)
    pat = cairo.LinearGradient(x, y, x, y + h)
    pat.add_color_stop_rgba(0.0, C_METAL_TOP[0], C_METAL_TOP[1], C_METAL_TOP[2], bg_alpha * a)
    pat.add_color_stop_rgba(0.32, C_METAL_MID[0], C_METAL_MID[1], C_METAL_MID[2], (bg_alpha + 0.03) * a)
    pat.add_color_stop_rgba(1.0, C_METAL_BOT[0], C_METAL_BOT[1], C_METAL_BOT[2], (bg_alpha + 0.05) * a)
    ctx.set_source(pat)
    ctx.fill()

    # Clipped interior metallic details (subtle diagonal sheen + fine brushed grain + accent glow)
    ctx.save()
    chamfered_rect(ctx, x, y, w, h, cut)
    ctx.clip()

    # Subtle diagonal brushed-metal highlight band
    sheen = cairo.LinearGradient(x, y, x + w * 0.65, y + h * 0.9)
    sheen.add_color_stop_rgba(0.0, 0.70, 0.84, 1.0, 0.045 * a)
    sheen.add_color_stop_rgba(0.35, 0.70, 0.84, 1.0, 0.012 * a)
    sheen.add_color_stop_rgba(0.55, 0.70, 0.84, 1.0, 0.032 * a)
    sheen.add_color_stop_rgba(1.0, 0.0, 0.0, 0.0, 0.0)
    ctx.set_source(sheen)
    ctx.rectangle(x, y, w, h)
    ctx.fill()

    # Very subtle horizontal micro-machining scanlines
    ctx.set_source_rgba(0.75, 0.88, 1.0, 0.016 * a)
    ctx.set_line_width(1.0)
    for ly in range(int(y) + 4, int(y + h), 4):
        ctx.move_to(x, ly + 0.5)
        ctx.line_to(x + w, ly + 0.5)
    ctx.stroke()

    # Optional top colored accent bar + soft radial downward wash
    if accent is not None:
        if accent_glow > 0.0:
            gpat = cairo.LinearGradient(x, y, x, y + min(72.0, h * 0.45))
            gpat.add_color_stop_rgba(0.0, accent[0], accent[1], accent[2], accent_glow * a)
            gpat.add_color_stop_rgba(1.0, accent[0], accent[1], accent[2], 0.0)
            ctx.set_source(gpat)
            ctx.rectangle(x, y, w, min(72.0, h * 0.45))
            ctx.fill()

        # Crisp 3.5px accent strip along top rim
        ctx.set_source_rgba(accent[0], accent[1], accent[2], 0.95 * a)
        ctx.rectangle(x + cut * 0.75, y, w - cut * 1.5, 3.5)
        ctx.fill()

    ctx.restore()

    # Outer machined steel bezel
    chamfered_rect(ctx, x + 0.6, y + 0.6, w - 1.2, h - 1.2, cut)
    bpat = cairo.LinearGradient(x, y, x, y + h)
    bpat.add_color_stop_rgba(0.0, C_BEVEL_HI[0], C_BEVEL_HI[1], C_BEVEL_HI[2], 0.34 * a)
    bpat.add_color_stop_rgba(0.25, C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.44 * a)
    bpat.add_color_stop_rgba(1.0, C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.22 * a)
    ctx.set_source(bpat)
    ctx.set_line_width(1.3)
    ctx.stroke()

    # Specular metallic top-edge glint (catches light like anodized aluminum/steel)
    if accent is None:
        glint = cairo.LinearGradient(x + cut, y, x + w - cut, y)
        glint.add_color_stop_rgba(0.0, C_BEVEL_HI[0], C_BEVEL_HI[1], C_BEVEL_HI[2], 0.0)
        glint.add_color_stop_rgba(0.22, C_BEVEL_HI[0], C_BEVEL_HI[1], C_BEVEL_HI[2], 0.42 * a)
        glint.add_color_stop_rgba(0.78, C_BEVEL_HI[0], C_BEVEL_HI[1], C_BEVEL_HI[2], 0.42 * a)
        glint.add_color_stop_rgba(1.0, C_BEVEL_HI[0], C_BEVEL_HI[1], C_BEVEL_HI[2], 0.0)
        ctx.set_source(glint)
        ctx.set_line_width(1.2)
        ctx.move_to(x + cut + 1, y + 1.0)
        ctx.line_to(x + w - cut - 1, y + 1.0)
        ctx.stroke()

    # Optional tactical corner brackets (chamfer-hugging PR blue ticks)
    if brackets:
        bl = 16.0
        ctx.set_source_rgba(bracket_color[0], bracket_color[1], bracket_color[2], 0.90 * a)
        ctx.set_line_width(2.0)
        ctx.set_line_cap(cairo.LINE_CAP_SQUARE)
        # Top-left chamfer bracket
        ctx.move_to(x, y + cut + bl)
        ctx.line_to(x, y + cut)
        ctx.line_to(x + cut, y)
        ctx.line_to(x + cut + bl, y)
        ctx.stroke()
        # Bottom-right chamfer bracket
        ctx.move_to(x + w, y + h - cut - bl)
        ctx.line_to(x + w, y + h - cut)
        ctx.line_to(x + w - cut, y + h)
        ctx.line_to(x + w - cut - bl, y + h)
        ctx.stroke()
        ctx.set_line_cap(cairo.LINE_CAP_BUTT)


def draw_recessed_well(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    cut: float = 6.0,
    alpha_scale: float = 1.0,
) -> None:
    """Dark recessed instrument cavity inside a metallic plate."""
    chamfered_rect(ctx, x, y, w, h, cut)
    ctx.set_source_rgba(C_WELL_BG[0], C_WELL_BG[1], C_WELL_BG[2], 0.84 * alpha_scale)
    ctx.fill_preserve()
    ctx.set_source_rgba(C_WELL_EDGE[0], C_WELL_EDGE[1], C_WELL_EDGE[2], 0.34 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.stroke()

    # Inner top shadow line for recessed depth
    ctx.set_source_rgba(0.0, 0.0, 0.0, 0.55 * alpha_scale)
    ctx.set_line_width(1.2)
    ctx.move_to(x + cut, y + 1.2)
    ctx.line_to(x + w - cut, y + 1.2)
    ctx.stroke()


def draw_chamfer_badge(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    text: str,
    accent: tuple[float, float, float],
    text_color: tuple[float, float, float] | None = None,
    fill_alpha: float = 0.20,
    border_alpha: float = 0.65,
    font_size: float = 14.5,
    alpha_scale: float = 1.0,
) -> None:
    chamfered_rect(ctx, x, y, w, h, cut=5.0)
    ctx.set_source_rgba(accent[0], accent[1], accent[2], fill_alpha * alpha_scale)
    ctx.fill_preserve()
    ctx.set_source_rgba(accent[0], accent[1], accent[2], border_alpha * alpha_scale)
    ctx.set_line_width(1.2)
    ctx.stroke()
    tc = text_color if text_color is not None else accent
    draw_text(
        ctx,
        text,
        x + w * 0.5,
        y + h * 0.5 + font_size * 0.35,
        font_size,
        tc,
        alpha_scale,
        bold=True,
        align="center",
        tracking=0.9,
    )


# ---------------------------------------------------------------------------
# Top 3-Tier Metallic Telemetry Cards (2560x1440)
# ---------------------------------------------------------------------------
def draw_tier_card(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    tier_idx: str,
    title: str,
    desc: str,
    accent: tuple[float, float, float],
    data: dict[str, np.ndarray],
    base_data: dict[str, np.ndarray],
    frame_idx: int,
    badge_text: str,
    is_hero: bool = False,
    is_baseline: bool = False,
    alpha_scale: float = 1.0,
) -> None:
    draw_metallic_plate(
        ctx,
        x,
        y,
        w,
        h,
        cut=11.0,
        bg_alpha=0.92 if is_hero else 0.90,
        accent=accent,
        accent_glow=0.22 if is_hero else 0.11,
        brackets=is_hero,
        bracket_color=C_PR_BLUE_BRT,
        alpha_scale=alpha_scale,
    )

    pad = 20.0

    # Row 1: Tier index + Title + Desc + Gain Badge
    # Glowing indicator pip
    ctx.save()
    ctx.translate(x + pad + 6, y + 26.5)
    ctx.rotate(math.pi / 4.0)
    ctx.rectangle(-4.2, -4.2, 8.4, 8.4)
    ctx.set_source_rgba(accent[0], accent[1], accent[2], alpha_scale)
    ctx.fill()
    ctx.restore()

    draw_text(ctx, tier_idx, x + pad + 20, y + 32, 16.0, accent, alpha_scale, bold=True, tracking=1.0)
    tw_title = draw_text(ctx, title, x + pad + 54, y + 32, 19.0, C_TEXT_HI, alpha_scale, bold=True, tracking=1.4, shadow=True)
    draw_text(ctx, f"// {desc}", x + pad + 66 + tw_title, y + 31.5, 13.5, C_TEXT_LO, alpha_scale, tracking=0.8)

    # Right gain badge
    bw = 166.0 if not is_baseline else 108.0
    bh = 26.0
    bx = x + w - pad - bw
    by = y + 13.0
    draw_chamfer_badge(
        ctx,
        bx,
        by,
        bw,
        bh,
        badge_text,
        accent=C_TEXT_LO if is_baseline else accent,
        text_color=C_TEXT_MID if is_baseline else (C_TEXT_HI if is_hero else accent),
        fill_alpha=0.14 if is_baseline else (0.28 if is_hero else 0.18),
        border_alpha=0.45 if is_baseline else (0.85 if is_hero else 0.60),
        font_size=13.5,
        alpha_scale=alpha_scale,
    )

    # Etched metallic horizontal rule
    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.28 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(x + pad, y + 46.5)
    ctx.line_to(x + w - pad, y + 46.5)
    ctx.stroke()

    # Row 2: Hero live FPS + ms (left)  |  AVG / 1% LOW / 0.1% LOW (right)
    fps_val = data["disp_fps"][frame_idx]
    fms_val = data["disp_fms"][frame_idx]

    # Giant tabular FPS number right-aligned cleanly beside FPS / ms stack
    fps_str = f"{fps_val:.0f}"
    draw_text(
        ctx,
        fps_str,
        x + pad + 106,
        y + 106,
        62.0,
        C_TEXT_HI,
        alpha_scale,
        bold=True,
        align="right",
        shadow=True,
    )
    # Unit + live frame time stacked right of FPS
    unit_x = x + pad + 118
    draw_text(ctx, "FPS", unit_x, y + 79, 16.5, accent, alpha_scale, bold=True, tracking=1.6)
    draw_text(ctx, f"{fms_val:4.1f} ms", unit_x, y + 105, 19.5, C_TEXT_MID, alpha_scale, bold=True)

    # Vertical etched divider
    div_x = x + 266.0
    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.30 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(div_x, y + 57)
    ctx.line_to(div_x, y + 112)
    ctx.stroke()

    # Cumulative running stats (AVG / 1% LOW / 0.1% LOW) with multiplier paired cleanly on the label line
    stat_x0 = div_x + 22.0
    stat_w = (x + w - pad - stat_x0) / 3.0
    stats = [
        ("AVG FPS", data["run_avg"][frame_idx], base_data["run_avg"][frame_idx]),
        ("1% LOW", data["run_p1"][frame_idx], base_data["run_p1"][frame_idx]),
        ("0.1% LOW", data["run_p01"][frame_idx], base_data["run_p01"][frame_idx]),
    ]
    for s_idx, (slbl, sval, bval) in enumerate(stats):
        sx = stat_x0 + s_idx * stat_w
        if s_idx > 0:
            ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.16 * alpha_scale)
            ctx.set_line_width(1.0)
            ctx.move_to(sx - 10, y + 60)
            ctx.line_to(sx - 10, y + 108)
            ctx.stroke()
        draw_text(ctx, slbl, sx, y + 71, 12.5, C_TEXT_LO, alpha_scale, bold=True, tracking=1.1)
        if not is_baseline and bval > 0.1:
            mult = sval / bval
            draw_text(ctx, f"{mult:.2f}×", sx + stat_w - 20, y + 71, 13.0, accent, 0.95 * alpha_scale, bold=True, align="right")
        draw_text(ctx, f"{sval:.1f}", sx, y + 106, 30.0, C_TEXT_HI if s_idx == 0 else C_TEXT_MID, alpha_scale, bold=True, shadow=True)

    # Row 3: Recessed hardware telemetry footer strip (CPU | GPU | DCs | TRIS)
    well_x = x + 14.0
    well_y = y + 122.0
    well_w = w - 28.0
    well_h = 36.0
    draw_recessed_well(ctx, well_x, well_y, well_w, well_h, cut=5.0, alpha_scale=alpha_scale)

    cpu_v = data["disp_cpu"][frame_idx]
    gpu_v = data["disp_gpu"][frame_idx]
    dc_v = data["disp_dc"][frame_idx]
    tri_v = data["disp_tri"][frame_idx] / 1000.0
    base_dc_v = max(1.0, base_data["disp_dc"][frame_idx])
    dc_delta = (dc_v / base_dc_v - 1.0) * 100.0

    cells = [
        ("CPU", f"{cpu_v:4.2f} ms", accent if (not is_baseline and cpu_v < base_data["disp_cpu"][frame_idx] * 0.85) else C_TEXT_HI, 0.24),
        ("GPU", f"{gpu_v:4.2f} ms", C_TEXT_HI, 0.23),
        ("DCs", f"{dc_v:,.0f}" + (f" ({dc_delta:+.0f}%)" if (not is_baseline and abs(dc_delta) >= 5.0) else ""), accent if (not is_baseline and dc_delta <= -10.0) else C_TEXT_HI, 0.32),
        ("TRIS", f"{tri_v:,.0f}K", C_TEXT_MID, 0.21),
    ]
    cx = well_x
    for c_idx, (clbl, cval, ccol, frac_w) in enumerate(cells):
        cw = well_w * frac_w
        if c_idx > 0:
            ctx.set_source_rgba(C_WELL_EDGE[0], C_WELL_EDGE[1], C_WELL_EDGE[2], 0.35 * alpha_scale)
            ctx.set_line_width(1.0)
            ctx.move_to(cx, well_y + 7)
            ctx.line_to(cx, well_y + well_h - 7)
            ctx.stroke()
        draw_text(ctx, clbl, cx + 14, well_y + 23, 12.0, C_TEXT_LO, alpha_scale, bold=True, tracking=1.1)
        draw_text(ctx, cval, cx + cw - 14, well_y + 23.5, 14.5, ccol, alpha_scale, bold=True, align="right")
        cx += cw


# ---------------------------------------------------------------------------
# Bottom Integrated Triple-Comparison Telemetry Dock (2560x1440)
# ---------------------------------------------------------------------------
def _nice_ceil(val: float, steps: tuple[float, ...]) -> float:
    for s in steps:
        if val <= s:
            return s
    return math.ceil(val / 50.0) * 50.0


def _draw_triple_plot_well(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    title: str,
    subtitle: str,
    series_list: list[tuple[str, np.ndarray, tuple[float, float, float], str, bool]],
    frame_idx: int,
    win_frames: int,
    vmax: float,
    guides: list[tuple[float, str]],
    right_gutter: float,
    alpha_scale: float = 1.0,
) -> None:
    """Draw a recessed dark-steel graph well with 3 crisp anti-aliased series."""
    draw_recessed_well(ctx, x, y, w, h, cut=7.0, alpha_scale=alpha_scale)

    # Mini top bar inside well
    hdr_h = 30.0
    ctx.set_source_rgba(C_METAL_TOP[0], C_METAL_TOP[1], C_METAL_TOP[2], 0.45 * alpha_scale)
    ctx.rectangle(x + 1, y + 1, w - 2, hdr_h)
    ctx.fill()
    ctx.set_source_rgba(C_WELL_EDGE[0], C_WELL_EDGE[1], C_WELL_EDGE[2], 0.28 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(x + 1, y + hdr_h + 0.5)
    ctx.line_to(x + w - 1, y + hdr_h + 0.5)
    ctx.stroke()

    tw = draw_text(ctx, title, x + 16, y + 20.5, 14.5, C_TEXT_HI, alpha_scale, bold=True, tracking=1.6)
    draw_text(ctx, subtitle, x + 28 + tw, y + 20, 12.0, C_TEXT_LO, alpha_scale, tracking=1.0)

    # Live synchronized triple readout pills right-aligned in well header
    rx = x + w - 16
    for _name, _arr, col, live_txt, _dashed in reversed(series_list):
        tw_val = draw_text(ctx, live_txt, rx, y + 20.5, 14.5, col, alpha_scale, bold=True, align="right")
        dot_x = rx - tw_val - 12
        ctx.rectangle(dot_x - 4, y + 11.5, 7, 7)
        ctx.set_source_rgba(col[0], col[1], col[2], alpha_scale)
        ctx.fill()
        rx = dot_x - 20

    # Plot coordinate box
    px0 = x + 16.0
    px1 = x + w - right_gutter
    pw = px1 - px0
    py_top = y + hdr_h + 12.0
    py_bot = y + h - 22.0
    ph = py_bot - py_top

    # Vertical time-grid markers (-10s, -5s, NOW)
    win_sec = win_frames / float(FPS)
    for frac, tlbl in ((0.0, f"-{win_sec:.0f}s"), (0.5, f"-{win_sec * 0.5:.0f}s"), (1.0, "NOW")):
        vx = px0 + frac * pw
        if 0.0 < frac < 1.0:
            ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.14 * alpha_scale)
            ctx.set_line_width(1.0)
            ctx.set_dash([3.0, 5.0])
            ctx.move_to(vx, py_top)
            ctx.line_to(vx, py_bot)
            ctx.stroke()
            ctx.set_dash([])
        al = "left" if frac == 0.0 else ("right" if frac == 1.0 else "center")
        draw_text(ctx, tlbl, vx, y + h - 6.5, 11.0, C_TEXT_LO, 0.85 * alpha_scale, align=al, tracking=0.6)

    # Horizontal dashed reference guides + axis labels
    for gval, glbl in guides:
        frac = gval / vmax
        if 0.02 < frac < 0.98:
            ly = py_bot - frac * ph
            ctx.set_source_rgba(C_BEVEL_HI[0], C_BEVEL_HI[1], C_BEVEL_HI[2], 0.13 * alpha_scale)
            ctx.set_line_width(1.0)
            ctx.set_dash([5.0, 5.0])
            ctx.move_to(px0, ly)
            ctx.line_to(px1, ly)
            ctx.stroke()
            ctx.set_dash([])
            draw_text(ctx, glbl, px1 + 10, ly + 4.0, 11.5, C_TEXT_LO, alpha_scale, bold=True)

    # Crisp baseline axis
    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.30 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(px0, py_bot)
    ctx.line_to(px1, py_bot)
    ctx.stroke()

    # Plot curves
    i0 = max(0, frame_idx - win_frames + 1)
    n_pts = frame_idx - i0 + 1
    if n_pts < 2:
        return

    step = pw / float(win_frames - 1)
    x_start = px0 + (win_frames - n_pts) * step
    stride = 2 if n_pts > 240 else 1

    # Clipped plot region so strokes/fills stay razor-clean inside the well
    ctx.save()
    ctx.rectangle(px0 - 1, py_top - 4, pw + 8, ph + 6)
    ctx.clip()

    for idx_s, (_name, arr, col, _live_txt, is_dashed) in enumerate(series_list):
        seg = arr[i0 : frame_idx + 1]
        is_top_hero = (idx_s == len(series_list) - 1)

        pts: list[tuple[float, float]] = []
        for k in range(0, n_pts, stride):
            px = x_start + k * step
            py = py_bot - min(1.0, max(0.0, seg[k] / vmax)) * ph
            pts.append((px, py))
        last_x = x_start + (n_pts - 1) * step
        last_y = py_bot - min(1.0, max(0.0, seg[-1] / vmax)) * ph
        if pts[-1][0] != last_x:
            pts.append((last_x, last_y))

        # Delicate vertical gradient area fill under curve
        if not is_dashed:
            ctx.new_path()
            ctx.move_to(pts[0][0], py_bot)
            for px, py in pts:
                ctx.line_to(px, py)
            ctx.line_to(last_x, py_bot)
            ctx.close_path()
            fpat = cairo.LinearGradient(0, py_top, 0, py_bot)
            top_a = (0.18 if is_top_hero else 0.10) * alpha_scale
            fpat.add_color_stop_rgba(0.0, col[0], col[1], col[2], top_a)
            fpat.add_color_stop_rgba(0.85, col[0], col[1], col[2], 0.02 * alpha_scale)
            fpat.add_color_stop_rgba(1.0, col[0], col[1], col[2], 0.0)
            ctx.set_source(fpat)
            ctx.fill()

        # Soft PR-blue outer glow on the hero OPTI + MT trace
        if is_top_hero:
            ctx.new_path()
            ctx.move_to(pts[0][0], pts[0][1])
            for px, py in pts[1:]:
                ctx.line_to(px, py)
            ctx.set_source_rgba(C_PR_BLUE_BRT[0], C_PR_BLUE_BRT[1], C_PR_BLUE_BRT[2], 0.24 * alpha_scale)
            ctx.set_line_width(7.0)
            ctx.set_line_join(cairo.LINE_JOIN_ROUND)
            ctx.stroke()

        # Main crisp stroke
        ctx.new_path()
        ctx.move_to(pts[0][0], pts[0][1])
        for px, py in pts[1:]:
            ctx.line_to(px, py)
        if is_dashed:
            ctx.set_dash([9.0, 6.0])
        ctx.set_source_rgba(col[0], col[1], col[2], 0.98 * alpha_scale)
        ctx.set_line_width(2.9 if is_top_hero else 2.3)
        ctx.set_line_join(cairo.LINE_JOIN_ROUND)
        ctx.stroke()
        if is_dashed:
            ctx.set_dash([])

        # Luminous endpoint beacon
        ctx.arc(last_x, last_y, 6.2 if is_top_hero else 4.8, 0, 2 * math.pi)
        ctx.set_source_rgba(col[0], col[1], col[2], 0.28 * alpha_scale)
        ctx.fill()
        ctx.arc(last_x, last_y, 3.6 if is_top_hero else 3.0, 0, 2 * math.pi)
        ctx.set_source_rgba(col[0], col[1], col[2], alpha_scale)
        ctx.fill()
        ctx.arc(last_x, last_y, 1.4, 0, 2 * math.pi)
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.90 * alpha_scale)
        ctx.fill()

    ctx.restore()


def draw_bottom_dock(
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
    dx, dy, dw, dh = 32.0, 1118.0, W - 64.0, 298.0
    draw_metallic_plate(
        ctx,
        dx,
        dy,
        dw,
        dh,
        cut=12.0,
        bg_alpha=0.90,
        accent=None,
        brackets=True,
        bracket_color=C_PR_BLUE,
        alpha_scale=alpha_scale,
    )

    # --- Top integrated metallic header strip (46px) ---
    hdr_y = dy
    hdr_h = 46.0

    # Left PR blue vertical beacon + map title + hotzone tag
    ctx.set_source_rgba(C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], alpha_scale)
    ctx.rectangle(dx + 18, hdr_y + 11, 4.5, 24)
    ctx.fill()

    tw_map = draw_text(ctx, spec.title, dx + 34, hdr_y + 30.5, 22.0, C_TEXT_HI, alpha_scale, bold=True, tracking=2.0, shadow=True)
    tag_x = dx + 48 + tw_map
    tag_w = measure_text(ctx, spec.layer_tag, 13.0, bold=True, tracking=1.0) + 26.0
    draw_chamfer_badge(
        ctx,
        tag_x,
        hdr_y + 11.5,
        tag_w,
        23.0,
        spec.layer_tag,
        accent=C_PR_BLUE,
        text_color=C_PR_BLUE_BRT,
        fill_alpha=0.18,
        border_alpha=0.55,
        font_size=12.5,
        alpha_scale=alpha_scale,
    )
    draw_text(ctx, spec.subtitle, tag_x + tag_w + 16, hdr_y + 28.5, 14.0, C_TEXT_MID, alpha_scale, tracking=0.8)

    # Right side: inline series legend + live 30s timecode
    elapsed_s = frame_idx / float(FPS)
    total_s = total_frames / float(FPS)
    tc_cur = f"00:{elapsed_s:04.1f}"
    tc_tot = f"/ 00:{total_s:04.1f}"
    tw_tot = draw_text(ctx, tc_tot, dx + dw - 20, hdr_y + 29, 14.5, C_TEXT_LO, alpha_scale, bold=True, align="right")
    tw_cur = draw_text(ctx, tc_cur, dx + dw - 26 - tw_tot, hdr_y + 29.5, 16.5, C_TEXT_HI, alpha_scale, bold=True, align="right")

    # Vertical separator left of timecode
    sep_x = dx + dw - 44 - tw_tot - tw_cur
    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.35 * alpha_scale)
    ctx.set_line_width(1.0)
    ctx.move_to(sep_x, hdr_y + 12)
    ctx.line_to(sep_x, hdr_y + 34)
    ctx.stroke()

    # Inline compact legend chips left of separator
    lx = sep_x - 20
    for lbl, col in (("OPTI + MT", C_OPTI_MT), ("RETAIL + MT", C_RETAIL_MT), ("RETAIL", C_RETAIL)):
        tw_l = draw_text(ctx, lbl, lx, hdr_y + 28.5, 13.5, C_TEXT_MID, alpha_scale, bold=True, align="right", tracking=1.0)
        sq_x = lx - tw_l - 15
        ctx.rectangle(sq_x, hdr_y + 18.5, 9, 9)
        ctx.set_source_rgba(col[0], col[1], col[2], alpha_scale)
        ctx.fill()
        lx = sq_x - 20

    # Full-width glowing PR-blue timeline progress rail along seam (y = dy + hdr_h)
    rail_x = dx + 16.0
    rail_y = dy + hdr_h
    rail_w = dw - 32.0
    prog = min(1.0, max(0.0, frame_idx / float(max(1, total_frames - 1))))

    ctx.set_source_rgba(1.0, 1.0, 1.0, 0.08 * alpha_scale)
    ctx.rectangle(rail_x, rail_y, rail_w, 2.5)
    ctx.fill()

    if prog > 0.002:
        fill_w = rail_w * prog
        rpat = cairo.LinearGradient(rail_x, rail_y, rail_x + fill_w, rail_y)
        rpat.add_color_stop_rgba(0.0, C_PR_BLUE_DEEP[0], C_PR_BLUE_DEEP[1], C_PR_BLUE_DEEP[2], 0.9 * alpha_scale)
        rpat.add_color_stop_rgba(0.85, C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], alpha_scale)
        rpat.add_color_stop_rgba(1.0, C_PR_BLUE_BRT[0], C_PR_BLUE_BRT[1], C_PR_BLUE_BRT[2], alpha_scale)
        ctx.set_source(rpat)
        ctx.rectangle(rail_x, rail_y, fill_w, 2.5)
        ctx.fill()
        # Bright progress tip spark
        ctx.arc(rail_x + fill_w, rail_y + 1.25, 3.2, 0, 2 * math.pi)
        ctx.set_source_rgba(C_PR_BLUE_BRT[0], C_PR_BLUE_BRT[1], C_PR_BLUE_BRT[2], alpha_scale)
        ctx.fill()

    # --- Side-by-side recessed triple-comparison graph wells ---
    win_frames = 600  # 10s rolling window at 60fps (fits 30s flyover crisply!)
    well_y = dy + hdr_h + 12.0
    well_h = 212.0
    gap = 16.0
    inner_w = dw - 32.0
    left_w = round(inner_w * 0.51)
    right_w = inner_w - left_w - gap

    # Auto-compute crisp axis caps from actual track data if not explicitly set
    ft_max = spec.ft_max_ms
    if ft_max is None:
        p99_ft = float(np.percentile(retail_data["fms_60"], 99.5))
        ft_max = _nice_ceil(p99_ft * 1.15, (10.0, 12.5, 16.0, 20.0, 25.0, 33.3, 40.0))

    ft_guides_candidates = [
        (4.17, "4.2ms · 240"),
        (8.33, "8.3ms · 120"),
        (16.67, "16.7ms · 60"),
        (25.0, "25.0ms · 40"),
        (33.33, "33.3ms · 30"),
    ]
    # Keep well-spaced iconic refresh-rate milestones (at least 15% plot separation)
    ft_guides: list[tuple[float, str]] = []
    for v, l in ft_guides_candidates:
        if 0.13 * ft_max <= v <= 0.90 * ft_max:
            if not ft_guides or (v - ft_guides[-1][0]) >= 0.15 * ft_max:
                ft_guides.append((v, l))

    # LEFT WELL: FRAME TIME (ms) — lower is better, pacing & stutter microscope
    _draw_triple_plot_well(
        ctx,
        x=dx + 16.0,
        y=well_y,
        w=left_w,
        h=well_h,
        title="FRAME TIME",
        subtitle="ms  ·  LOWER IS BETTER",
        series_list=[
            ("Retail", retail_data["fms_60"], C_RETAIL, f"{retail_data['disp_fms'][frame_idx]:.1f} ms", False),
            ("Retail + MT", mt_data["fms_60"], C_RETAIL_MT, f"{mt_data['disp_fms'][frame_idx]:.1f} ms", False),
            ("Opti + MT", opti_data["fms_60"], C_OPTI_MT, f"{opti_data['disp_fms'][frame_idx]:.1f} ms", False),
        ],
        frame_idx=frame_idx,
        win_frames=win_frames,
        vmax=ft_max,
        guides=ft_guides,
        right_gutter=104.0,
        alpha_scale=alpha_scale,
    )

    # RIGHT WELL: Configurable (default: LIVE FPS, or CPU SUBMIT ms, or DRAW CALLS)
    rx = dx + 16.0 + left_w + gap
    if right_graph == "dc":
        dc_max = spec.dc_max
        if dc_max is None:
            mx = max(float(np.max(retail_data["dc_60"])), float(np.max(mt_data["dc_60"])))
            dc_max = _nice_ceil(mx * 1.12, (2000.0, 3000.0, 4000.0, 5000.0, 6000.0))
        step_g = 1000.0 if dc_max >= 3500 else 500.0
        dc_guides = [(v, f"{v/1000.0:g}k") for v in np.arange(step_g, dc_max * 0.95, step_g)]
        _draw_triple_plot_well(
            ctx,
            x=rx,
            y=well_y,
            w=right_w,
            h=well_h,
            title="DRAW CALLS",
            subtitle="PER FRAME  ·  LOWER IS BETTER",
            series_list=[
                ("Retail", retail_data["dc_60"], C_RETAIL, f"{retail_data['disp_dc'][frame_idx]:,.0f}", False),
                ("Retail + MT", mt_data["dc_60"], C_RETAIL_MT, f"{mt_data['disp_dc'][frame_idx]:,.0f}", True),
                ("Opti + MT", opti_data["dc_60"], C_OPTI_MT, f"{opti_data['disp_dc'][frame_idx]:,.0f}", False),
            ],
            frame_idx=frame_idx,
            win_frames=win_frames,
            vmax=dc_max,
            guides=dc_guides,
            right_gutter=66.0,
            alpha_scale=alpha_scale,
        )
    elif right_graph == "cpu":
        cpu_max = spec.cpu_max_ms
        if cpu_max is None:
            mx = float(np.percentile(retail_data["cpu_60"], 99.5))
            cpu_max = _nice_ceil(mx * 1.15, (6.0, 8.0, 10.0, 12.0, 16.0, 20.0))
        step_g = 2.0 if cpu_max <= 10.0 else 4.0
        cpu_guides = [(v, f"{v:g} ms") for v in np.arange(step_g, cpu_max * 0.95, step_g)]
        _draw_triple_plot_well(
            ctx,
            x=rx,
            y=well_y,
            w=right_w,
            h=well_h,
            title="CPU RENDER SUBMIT",
            subtitle="ms  ·  LOWER IS BETTER",
            series_list=[
                ("Retail", retail_data["cpu_60"], C_RETAIL, f"{retail_data['disp_cpu'][frame_idx]:.2f} ms", False),
                ("Retail + MT", mt_data["cpu_60"], C_RETAIL_MT, f"{mt_data['disp_cpu'][frame_idx]:.2f} ms", False),
                ("Opti + MT", opti_data["cpu_60"], C_OPTI_MT, f"{opti_data['disp_cpu'][frame_idx]:.2f} ms", False),
            ],
            frame_idx=frame_idx,
            win_frames=win_frames,
            vmax=cpu_max,
            guides=cpu_guides,
            right_gutter=74.0,
            alpha_scale=alpha_scale,
        )
    else:
        fps_max = spec.fps_max
        if fps_max is None:
            mx = float(np.percentile(opti_data["fps_60"], 99.5))
            fps_max = _nice_ceil(mx * 1.15, (120.0, 180.0, 240.0, 300.0, 360.0, 480.0, 600.0))
        step_g = 60.0 if fps_max <= 300.0 else 100.0
        fps_guides = [(v, f"{v:.0f} fps") for v in np.arange(step_g, fps_max * 0.95, step_g)]
        _draw_triple_plot_well(
            ctx,
            x=rx,
            y=well_y,
            w=right_w,
            h=well_h,
            title="FRAMERATE",
            subtitle="FPS  ·  HIGHER IS BETTER",
            series_list=[
                ("Retail", retail_data["fps_60"], C_RETAIL, f"{retail_data['disp_fps'][frame_idx]:.0f} fps", False),
                ("Retail + MT", mt_data["fps_60"], C_RETAIL_MT, f"{mt_data['disp_fps'][frame_idx]:.0f} fps", False),
                ("Opti + MT", opti_data["fps_60"], C_OPTI_MT, f"{opti_data['disp_fps'][frame_idx]:.0f} fps", False),
            ],
            frame_idx=frame_idx,
            win_frames=win_frames,
            vmax=fps_max,
            guides=fps_guides,
            right_gutter=76.0,
            alpha_scale=alpha_scale,
        )

    # Bottom micro-legend footer inside lower metallic lip
    fy = dy + dh - 8.5
    draw_text(
        ctx,
        "MT = MULTITHREADED RENDERER + ENGINE FIXES   ·   OPTI = OFFLINE ASSET OPTIMIZATION",
        dx + 20,
        fy,
        11.0,
        C_TEXT_LO,
        0.92 * alpha_scale,
        tracking=1.0,
    )
    draw_text(
        ctx,
        "10s ROLLING WINDOW   ·   ZERO-OVERLAY BENCHMARK TELEMETRY   ·   1440p60 HIGH",
        dx + dw - 20,
        fy,
        11.0,
        C_TEXT_LO,
        0.85 * alpha_scale,
        align="right",
        tracking=1.0,
    )


def draw_split_divider(ctx: cairo.Context, alpha_scale: float = 1.0) -> None:
    """Clean metallic center seam that stops at the top cards and bottom dock."""
    cx = W * 0.5
    y0, y1 = 204.0, 1108.0
    pat = cairo.LinearGradient(cx - 10, 0, cx + 10, 0)
    pat.add_color_stop_rgba(0.0, 0.0, 0.0, 0.0, 0.0)
    pat.add_color_stop_rgba(0.5, 0.0, 0.0, 0.0, 0.45 * alpha_scale)
    pat.add_color_stop_rgba(1.0, 0.0, 0.0, 0.0, 0.0)
    ctx.set_source(pat)
    ctx.rectangle(cx - 10, y0, 20, y1 - y0)
    ctx.fill()

    ctx.set_source_rgba(C_PR_BLUE_BRT[0], C_PR_BLUE_BRT[1], C_PR_BLUE_BRT[2], 0.72 * alpha_scale)
    ctx.set_line_width(1.8)
    ctx.move_to(cx, y0)
    ctx.line_to(cx, y1)
    ctx.stroke()

    # Subtle side tags near bottom of viewport
    draw_chamfer_badge(ctx, cx - 134, y1 - 36, 120, 26, "◄ RETAIL", C_RETAIL, C_TEXT_HI, 0.28, 0.72, 12.5, alpha_scale)
    draw_chamfer_badge(ctx, cx + 14, y1 - 36, 136, 26, "OPTI + MT ►", C_OPTI_MT, C_TEXT_HI, 0.28, 0.80, 12.5, alpha_scale)


# ---------------------------------------------------------------------------
# PR Dark Metallic + Blue Slates (Intro / Map Transition / Triple-Bar Outro)
# ---------------------------------------------------------------------------
def _draw_slate_backdrop(ctx: cairo.Context, fade: float = 1.0) -> None:
    # Deep gunmetal radial vignette
    pat = cairo.RadialGradient(W * 0.5, H * 0.36, 100, W * 0.5, H * 0.5, W * 0.72)
    pat.add_color_stop_rgb(0.0, 0.088, 0.125, 0.178)
    pat.add_color_stop_rgb(0.55, 0.042, 0.060, 0.088)
    pat.add_color_stop_rgb(1.0, 0.018, 0.025, 0.038)
    ctx.set_source(pat)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    # Subtle PR tactical blueprint grid
    ctx.set_source_rgba(C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], 0.045 * fade)
    ctx.set_line_width(1.0)
    grid = 64
    for gx in range(grid, W, grid):
        ctx.move_to(gx + 0.5, 0)
        ctx.line_to(gx + 0.5, H)
    for gy in range(grid, H, grid):
        ctx.move_to(0, gy + 0.5)
        ctx.line_to(W, gy + 0.5)
    ctx.stroke()

    # Subtle outer metallic viewport frame & corner reticles
    m = 36.0
    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.22 * fade)
    ctx.set_line_width(1.0)
    ctx.rectangle(m, m, W - 2 * m, H - 2 * m)
    ctx.stroke()

    bl = 28.0
    ctx.set_source_rgba(C_PR_BLUE[0], C_PR_BLUE[1], C_PR_BLUE[2], 0.80 * fade)
    ctx.set_line_width(2.2)
    for sx, sy, dx_s, dy_s in (
        (m, m, 1, 1),
        (W - m, m, -1, 1),
        (m, H - m, 1, -1),
        (W - m, H - m, -1, -1),
    ):
        ctx.move_to(sx, sy + dy_s * bl)
        ctx.line_to(sx, sy)
        ctx.line_to(sx + dx_s * bl, sy)
        ctx.stroke()


def render_intro_slate(
    buf: np.ndarray,
    eyebrow: str,
    title: str,
    subtitle: str,
    tier_cards: list[tuple[str, str, str, tuple[float, float, float]]],
    footer: str,
    fade: float = 1.0,
) -> None:
    buf[:] = 0
    surf = cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)
    _draw_slate_backdrop(ctx, fade=fade)

    # Center metallic hero banner plate
    pw, ph = 1860.0, 560.0
    px, py = (W - pw) * 0.5, (H - ph) * 0.5 - 30.0
    draw_metallic_plate(
        ctx,
        px,
        py,
        pw,
        ph,
        cut=18.0,
        bg_alpha=0.82,
        accent=C_PR_BLUE,
        accent_glow=0.18,
        brackets=True,
        bracket_color=C_PR_BLUE_BRT,
        alpha_scale=fade,
    )

    draw_text(ctx, eyebrow, W * 0.5, py + 92, 22.0, C_PR_BLUE_BRT, fade, bold=True, align="center", tracking=4.5)
    draw_text(ctx, title, W * 0.5, py + 178, 72.0, C_TEXT_HI, fade, bold=True, align="center", tracking=2.0, shadow=True)
    draw_text(ctx, subtitle, W * 0.5, py + 236, 26.0, C_TEXT_MID, fade, align="center", tracking=1.2)

    # Thin metallic divider
    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.30 * fade)
    ctx.set_line_width(1.0)
    ctx.move_to(px + 90, py + 286)
    ctx.line_to(px + pw - 90, py + 286)
    ctx.stroke()

    # 3 Tier cards explaining Retail / Retail + MT / Opti + MT
    if tier_cards:
        gap = 32.0
        cw = (pw - 180.0 - gap * (len(tier_cards) - 1)) / len(tier_cards)
        ch = 166.0
        cx0 = px + 90.0
        cy = py + 328.0
        for idx, (tag, name, desc, col) in enumerate(tier_cards):
            cx = cx0 + idx * (cw + gap)
            draw_metallic_plate(
                ctx,
                cx,
                cy,
                cw,
                ch,
                cut=10.0,
                bg_alpha=0.92,
                accent=col,
                accent_glow=0.14 if idx == 2 else 0.08,
                brackets=(idx == 2),
                bracket_color=C_PR_BLUE_BRT,
                alpha_scale=fade,
            )
            draw_text(ctx, tag, cx + 26, cy + 44, 15.0, col, fade, bold=True, tracking=2.0)
            draw_text(ctx, name, cx + 26, cy + 88, 30.0, C_TEXT_HI, fade, bold=True, tracking=1.5, shadow=True)
            draw_text(ctx, desc, cx + 26, cy + 128, 17.5, C_TEXT_MID, fade, tracking=0.4)

    draw_text(ctx, footer, W * 0.5, H - 78, 18.0, C_TEXT_LO, fade, align="center", tracking=1.8)


def render_outro_frame(
    buf: np.ndarray,
    summary_rows: list[dict[str, Any]],
    progress: float,
    fade: float = 1.0,
) -> None:
    """Triple-bar horizontal benchmark summary (Retail vs Retail + MT vs Opti + MT)."""
    buf[:] = 0
    surf = cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)
    _draw_slate_backdrop(ctx, fade=fade)

    draw_text(
        ctx,
        "100-PLAYER BATTLE HOTZONE SUMMARY  //  1440p60 HIGH  ·  30s FLYOVERS",
        W * 0.5,
        112,
        20.0,
        C_PR_BLUE_BRT,
        fade,
        bold=True,
        align="center",
        tracking=3.2,
    )
    draw_text(
        ctx,
        "RETAIL  vs.  RETAIL + MT  vs.  OPTI + MT",
        W * 0.5,
        180,
        52.0,
        C_TEXT_HI,
        fade,
        bold=True,
        align="center",
        tracking=2.4,
        shadow=True,
    )

    cx, cy, cw, ch = 128.0, 232.0, W - 256.0, 1054.0
    draw_metallic_plate(
        ctx,
        cx,
        cy,
        cw,
        ch,
        cut=16.0,
        bg_alpha=0.86,
        accent=C_PR_BLUE,
        accent_glow=0.10,
        brackets=True,
        bracket_color=C_PR_BLUE,
        alpha_scale=fade,
    )

    # Column headers + Legend
    draw_text(ctx, "HOTZONE MAP", cx + 44, cy + 54, 15.5, C_TEXT_LO, fade, bold=True, tracking=2.0)
    draw_text(ctx, "AVERAGE FPS  (HIGHER IS BETTER)", cx + 520, cy + 54, 15.5, C_TEXT_LO, fade, bold=True, tracking=2.0)
    draw_text(ctx, "TOTAL GAIN (OPTI + MT)", cx + cw - 44, cy + 54, 15.5, C_TEXT_LO, fade, bold=True, align="right", tracking=2.0)

    # Legend pills centered cleanly above bars
    lx = cx + 1100
    for lbl, col in (("RETAIL", C_RETAIL), ("RETAIL + MT", C_RETAIL_MT), ("OPTI + MT", C_OPTI_MT)):
        ctx.rectangle(lx, cy + 40, 14, 14)
        ctx.set_source_rgba(col[0], col[1], col[2], fade)
        ctx.fill()
        tw = draw_text(ctx, lbl, lx + 22, cy + 53, 15.5, C_TEXT_MID, fade, bold=True, tracking=1.2)
        lx += tw + 56

    ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.30 * fade)
    ctx.set_line_width(1.2)
    ctx.move_to(cx + 36, cy + 76)
    ctx.line_to(cx + cw - 36, cy + 76)
    ctx.stroke()

    ease = 1.0 - (1.0 - min(1.0, progress / 0.22)) ** 3
    max_fps = max(240.0, max(float(r["opti_fps"]) for r in summary_rows) * 1.18)
    max_fps = _nice_ceil(max_fps, (240.0, 300.0, 360.0, 420.0, 500.0))

    bar_x = cx + 520.0
    bar_max_w = 1120.0
    n_rows = max(1, len(summary_rows))
    row_h = (ch - 110.0) / n_rows

    for idx, r in enumerate(summary_rows):
        ry = cy + 96.0 + idx * row_h
        if idx > 0:
            ctx.set_source_rgba(C_BEVEL_MID[0], C_BEVEL_MID[1], C_BEVEL_MID[2], 0.16 * fade)
            ctx.set_line_width(1.0)
            ctx.move_to(cx + 36, ry - 12)
            ctx.line_to(cx + cw - 36, ry - 12)
            ctx.stroke()

        mid_y = ry + row_h * 0.44
        draw_text(ctx, r["name"], cx + 44, mid_y - 10, 30.0, C_TEXT_HI, fade, bold=True, tracking=1.4, shadow=True)
        draw_text(ctx, r["note"], cx + 44, mid_y + 24, 16.0, C_TEXT_LO, fade, tracking=0.6)

        # 3 stacked chamfered bars
        bars = [
            (r["retail_fps"], r.get("retail_p1", 0.0), C_RETAIL, 26.0, 0.88),
            (r["mt_fps"], r.get("mt_p1", 0.0), C_RETAIL_MT, 28.0, 0.92),
            (r["opti_fps"], r.get("opti_p1", 0.0), C_OPTI_MT, 34.0, 0.98),
        ]
        by = ry + (row_h - 112.0) * 0.42
        for b_idx, (val, p1_v, col, bh, ba) in enumerate(bars):
            bw = max(10.0, (val / max_fps) * bar_max_w * ease)
            # Subtle recessed bar track
            chamfered_rect(ctx, bar_x, by, bar_max_w, bh, cut=4.0)
            ctx.set_source_rgba(0.02, 0.03, 0.05, 0.60 * fade)
            ctx.fill()

            # Metallic gradient fill bar
            chamfered_rect(ctx, bar_x, by, bw, bh, cut=4.0)
            bpat = cairo.LinearGradient(bar_x, by, bar_x + bw, by)
            bpat.add_color_stop_rgba(0.0, col[0] * 0.72, col[1] * 0.72, col[2] * 0.72, ba * fade)
            bpat.add_color_stop_rgba(1.0, col[0], col[1], col[2], ba * fade)
            ctx.set_source(bpat)
            ctx.fill()

            val_txt = f"{val:5.1f} FPS"
            if p1_v > 0:
                val_txt += f"  (1% {p1_v:.0f})"
            draw_text(
                ctx,
                val_txt,
                bar_x + bw + 16,
                by + bh * 0.5 + (7.5 if b_idx == 2 else 6.0),
                20.0 if b_idx == 2 else 16.5,
                C_TEXT_HI if b_idx == 2 else col,
                fade,
                bold=True,
            )
            by += bh + 8.0

        # Right side gain summary
        mult = r["opti_fps"] / max(0.1, r["retail_fps"])
        pct = (mult - 1.0) * 100.0
        mt_mult = r["mt_fps"] / max(0.1, r["retail_fps"])
        draw_text(ctx, f"{mult:.2f}×  (+{pct:.0f}%)", cx + cw - 44, mid_y - 12, 34.0, C_PR_BLUE_BRT, fade, bold=True, align="right", shadow=True)
        draw_text(ctx, f"MT ALONE: {mt_mult:.2f}×   ·   {r['metrics']}", cx + cw - 44, mid_y + 24, 16.0, C_TEXT_MID, fade, align="right", tracking=0.5)

    draw_text(
        ctx,
        "MT = MULTITHREADED RENDERER + ENGINE FIXES   ·   OPTI = OFFLINE ASSET OPTIMIZATION   ·   100% RETAIL PRBF2.EXE COMPATIBLE",
        W * 0.5,
        H - 74,
        17.0,
        C_TEXT_MID,
        fade,
        align="center",
        tracking=1.6,
    )


# ---------------------------------------------------------------------------
# Video Frame I/O & Static BF2 Center-Cursor Inpainting (Resolution-Aware)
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


def detect_cursor_mask(mp4_path: Path) -> tuple[int, int, int, int, np.ndarray] | None:
    """Detect BF2's static centered DirectInput software cursor near (W/2, H/2)."""
    cx, cy = W // 2, H // 2
    y0, y1, x0, x1 = cy - 8, cy + 44, cx - 8, cx + 44
    samples: list[np.ndarray] = []
    for t in (2.0, 8.0, 15.0, 22.0, 27.0):
        cmd = [
            "ffmpeg", "-hide_banner", "-loglevel", "error",
            "-ss", f"{t:.2f}", "-i", str(mp4_path),
            "-vf", f"scale={W}:{H}:flags=lanczos",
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
    std = np.max(np.std(stack, axis=0), axis=2)
    mask = std < 4.5
    if int(mask.sum()) < 20 or int(mask.sum()) > 1200:
        return None
    dil = mask.copy()
    dil[1:, :] |= mask[:-1, :]
    dil[:-1, :] |= mask[1:, :]
    dil[:, 1:] |= mask[:, :-1]
    dil[:, :-1] |= mask[:, 1:]
    return (y0, y1, x0, x1, dil)


def inpaint_cursor_patch(frame: np.ndarray, cmask: tuple[int, int, int, int, np.ndarray]) -> None:
    """Fast local diffusion inpaint on the tiny static cursor mask."""
    y0, y1, x0, x1, mask = cmask
    patch = frame[y0:y1, x0:x1, :3].astype(np.float32)
    if not np.any(mask):
        return
    bg = np.median(patch[~mask], axis=0)
    patch[mask] = bg
    for _ in range(12):
        nb = (
            np.roll(patch, 1, axis=0)
            + np.roll(patch, -1, axis=0)
            + np.roll(patch, 1, axis=1)
            + np.roll(patch, -1, axis=1)
        ) * 0.25
        patch[mask] = nb[mask]
    frame[y0:y1, x0:x1, :3] = np.clip(patch + 0.5, 0, 255).astype(np.uint8)


def inpaint_bright_center_cursor(frame: np.ndarray) -> None:
    """Single-frame fallback cursor cleanup for static screenshot previews."""
    cx, cy = W // 2, H // 2
    y0, y1, x0, x1 = cy - 12, cy + 64, cx - 12, cx + 64
    patch = frame[y0:y1, x0:x1, :3].astype(np.float32)
    lum = patch[:, :, 2] * 0.299 + patch[:, :, 1] * 0.587 + patch[:, :, 0] * 0.114
    sat = np.max(patch, axis=2) - np.min(patch, axis=2)
    # Bright neutral cursor arrow near exact center
    mask = (lum > 185.0) & (sat < 35.0)
    if 15 < int(mask.sum()) < 1600:
        dil = mask.copy()
        for _ in range(3):
            m = dil.copy()
            dil[1:, :] |= m[:-1, :]
            dil[:-1, :] |= m[1:, :]
            dil[:, 1:] |= m[:, :-1]
            dil[:, :-1] |= m[:, 1:]
        inpaint_cursor_patch(frame, (y0, y1, x0, x1, dil))


# ---------------------------------------------------------------------------
# Full-Frame / Split-Screen Composite Pipeline
# ---------------------------------------------------------------------------
def composite_triple_frame(
    out_buf: np.ndarray,
    main_frame: np.ndarray,
    split_base_frame: np.ndarray | None,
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
    cursor_mask: tuple[int, int, int, int, np.ndarray] | None = None,
) -> None:
    if split_base_frame is not None:
        half = W // 2
        out_buf[:, :half, :] = split_base_frame[:, :half, :]
        out_buf[:, half:, :] = main_frame[:, half:, :]
    else:
        out_buf[:] = main_frame

    if cursor_mask is not None:
        inpaint_cursor_patch(out_buf, cursor_mask)

    if fade < 0.999:
        scale = np.uint16(max(0, min(256, int(round(fade * 256)))))
        out_buf[:] = ((out_buf.astype(np.uint16) * scale) >> 8).astype(np.uint8)

    surf = cairo.ImageSurface.create_for_data(out_buf, cairo.FORMAT_RGB24, W, H)
    ctx = cairo.Context(surf)

    # Subtle top & bottom edge vignette scrims so metallic HUD reads crisply on bright sky/desert
    top_scrim = cairo.LinearGradient(0, 0, 0, 220)
    top_scrim.add_color_stop_rgba(0.0, 0.015, 0.025, 0.040, 0.45 * fade)
    top_scrim.add_color_stop_rgba(1.0, 0.015, 0.025, 0.040, 0.0)
    ctx.set_source(top_scrim)
    ctx.rectangle(0, 0, W, 220)
    ctx.fill()

    bot_scrim = cairo.LinearGradient(0, H - 340, 0, H)
    bot_scrim.add_color_stop_rgba(0.0, 0.015, 0.025, 0.040, 0.0)
    bot_scrim.add_color_stop_rgba(1.0, 0.015, 0.025, 0.040, 0.52 * fade)
    ctx.set_source(bot_scrim)
    ctx.rectangle(0, H - 340, W, 340)
    ctx.fill()

    if split_base_frame is not None:
        draw_split_divider(ctx, alpha_scale=fade)

    # Top 3 metallic telemetry cards (32..772 | 910..1650 | 1788..2528)
    card_w = 740.0
    card_h = 172.0
    card_y = 24.0
    xs = (32.0, (W - card_w) * 0.5, W - 32.0 - card_w)

    base_avg = max(0.1, float(retail_track.summary["avg_fps"]))
    mt_mult = float(mt_track.summary["avg_fps"]) / base_avg
    mt_pct = (mt_mult - 1.0) * 100.0
    opti_mult = float(opti_track.summary["avg_fps"]) / base_avg
    opti_pct = (opti_mult - 1.0) * 100.0

    draw_tier_card(
        ctx,
        x=xs[0],
        y=card_y,
        w=card_w,
        h=card_h,
        tier_idx="01",
        title="RETAIL",
        desc="STOCK ENGINE",
        accent=C_RETAIL,
        data=retail_data,
        base_data=retail_data,
        frame_idx=frame_idx,
        badge_text="BASELINE",
        is_hero=False,
        is_baseline=True,
        alpha_scale=fade,
    )
    draw_tier_card(
        ctx,
        x=xs[1],
        y=card_y,
        w=card_w,
        h=card_h,
        tier_idx="02",
        title="RETAIL + MT",
        desc="MT + ENGINE FIXES",
        accent=C_RETAIL_MT,
        data=mt_data,
        base_data=retail_data,
        frame_idx=frame_idx,
        badge_text=f"{mt_mult:.2f}× · +{mt_pct:.0f}%",
        is_hero=False,
        is_baseline=False,
        alpha_scale=fade,
    )
    draw_tier_card(
        ctx,
        x=xs[2],
        y=card_y,
        w=card_w,
        h=card_h,
        tier_idx="03",
        title="OPTI + MT",
        desc="ASSETS + MT + FIXES",
        accent=C_OPTI_MT,
        data=opti_data,
        base_data=retail_data,
        frame_idx=frame_idx,
        badge_text=f"{opti_mult:.2f}× · +{opti_pct:.0f}%",
        is_hero=True,
        is_baseline=False,
        alpha_scale=fade,
    )

    draw_bottom_dock(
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
    im = Image.open(path).convert("RGB").resize((W, H), Image.Resampling.LANCZOS)
    rgb = np.asarray(im, dtype=np.uint8)
    bgr0 = np.empty((H, W, 4), dtype=np.uint8)
    bgr0[:, :, 0] = rgb[:, :, 2]
    bgr0[:, :, 1] = rgb[:, :, 1]
    bgr0[:, :, 2] = rgb[:, :, 0]
    bgr0[:, :, 3] = 255
    return bgr0


def render_design_previews(pdir: Path, right_graph: str = "fps", split_preview: bool = False) -> int:
    """Render 1440p preliminary design frames (flyover stills + intro + outro) for visual review."""
    pdir.mkdir(parents=True, exist_ok=True)
    res = REPO_ROOT / "bench" / "results"

    # 1. Intro slate
    buf = np.zeros((H, W, 4), dtype=np.uint8)
    render_intro_slate(
        buf,
        eyebrow="PROJECT REALITY: BF2  //  REFRACTOR 2 ENGINE",
        title="HOTZONE PERFORMANCE SHOWCASE",
        subtitle="30-Second 100-Player Battle Flyovers  ·  1440p60 High  ·  Triple Telemetry Comparison",
        tier_cards=[
            ("TIER 01 // BASELINE", "RETAIL", "Unmodified PR:BF2 retail engine & map assets", C_RETAIL),
            ("TIER 02 // RUNTIME", "RETAIL + MT", "Multithreaded renderer + engine fixes on stock assets", C_RETAIL_MT),
            ("TIER 03 // FULL STACK", "OPTI + MT", "Offline asset optimization + MT + engine fixes", C_OPTI_MT),
        ],
        footer="100% RETAIL PRBF2.EXE COMPATIBLE   ·   ZERO GAMEPLAY OR VISUAL REGRESSIONS   ·   ZERO-OVERLAY TELEMETRY",
        fade=1.0,
    )
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "00_intro_1440p.png"))

    # 2. Omaha Beach hotzone flyover preview frame (real battle_omaha_base + battle_omaha_opti_v2 CSV waveforms,
    #    scaled by measured rt_smoke_omaha_v7 MT factor for preliminary preview)
    omaha_retail = load_telemetry(res / "battle_omaha_base")
    omaha_opti_raw = load_telemetry(res / "battle_omaha_opti_v2")
    omaha_mt = synthesize_scaled_track(omaha_retail, fms_scale=0.472, cpu_scale=0.452, gpu_scale=0.512, dc_scale=1.0, spike_dampen=0.55, seed=11)
    omaha_opti_mt = synthesize_scaled_track(omaha_opti_raw, fms_scale=0.425, cpu_scale=0.390, gpu_scale=0.490, dc_scale=1.0, spike_dampen=0.45, seed=22)

    n_frames = 30 * FPS  # 1,800 frames (30s @ 60fps)
    f_idx = int(n_frames * 0.56)  # 16.8s into 30s flyover (rich full 10s rolling graph)
    d_ret = resample_to_video_fps(omaha_retail, n_frames)
    d_mt = resample_to_video_fps(omaha_mt, n_frames)
    d_opt = resample_to_video_fps(omaha_opti_mt, n_frames)

    omaha_spec = SegmentSpec(
        map_id="omaha_beach",
        title="OMAHA BEACH",
        layer_tag="100P BATTLE HOTZONE",
        subtitle="AAS 64  ·  1440p60 HIGH  ·  30s FLYOVER",
        transition_sub="Normandy Beachhead & Bluffs  ·  Peak Infantry & Armor Assault",
        video_mp4=Path(),
        split_base_mp4=None,
        retail_dir=res / "battle_omaha_base",
        retail_mt_dir=res / "rt_smoke_omaha_v7",
        opti_mt_dir=res / "battle_omaha_opti_v2",
    )

    bg_omaha = load_image_bgr0(res / "battle_omaha_opti_v2" / "shot_battle_omaha_opti_v2_f26668_01.bmp")
    inpaint_bright_center_cursor(bg_omaha)
    bg_omaha_base = None
    if split_preview:
        bg_omaha_base = load_image_bgr0(res / "battle_omaha_base" / "shot_battle_omaha_base_f26819_01.bmp")
        inpaint_bright_center_cursor(bg_omaha_base)

    composite_triple_frame(
        buf,
        main_frame=bg_omaha,
        split_base_frame=bg_omaha_base,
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
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "01_omaha_flyover_1440p.png"))

    # 3. Burning Sands bright daylight contrast test frame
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
        layer_tag="100P BATTLE HOTZONE",
        subtitle="AAS 128  ·  1440p60 HIGH  ·  30s FLYOVER",
        transition_sub="Dense Desert City & Armor Clash",
        video_mp4=Path(),
        split_base_mp4=None,
        retail_dir=res / "battle_burningsands_base",
        retail_mt_dir=res / "rt_smoke_burningsands_v7",
        opti_mt_dir=res / "battle_burningsands_opti_v2",
    )
    bg_bs = load_image_bgr0(res / "battle_burningsands_base" / "shot_battle_burningsands_base_f34407_01.bmp")
    inpaint_bright_center_cursor(bg_bs)
    composite_triple_frame(
        buf,
        main_frame=bg_bs,
        split_base_frame=None,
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
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "02_burningsands_flyover_1440p.png"))

    # 4. Outro triple-bar summary preview
    outro_rows = [
        {
            "name": "OMAHA BEACH",
            "note": "AAS 64 · Beachhead, bunkers & foliage",
            "retail_fps": omaha_retail.summary["avg_fps"],
            "retail_p1": omaha_retail.summary["p1_low_fps"],
            "mt_fps": omaha_mt.summary["avg_fps"],
            "mt_p1": omaha_mt.summary["p1_low_fps"],
            "opti_fps": omaha_opti_mt.summary["avg_fps"],
            "opti_p1": omaha_opti_mt.summary["p1_low_fps"],
            "metrics": "DC -52%  ·  CPU -71%",
        },
        {
            "name": "DONBAS",
            "note": "AAS 32 · Treeline combat & artillery",
            "retail_fps": 90.8,
            "retail_p1": 67.7,
            "mt_fps": 168.4,
            "mt_p1": 118.2,
            "opti_fps": 218.5,
            "opti_p1": 154.0,
            "metrics": "DC -47%  ·  CPU -68%",
        },
        {
            "name": "BURNING SANDS",
            "note": "AAS 128 · Desert city & 1500m VD",
            "retail_fps": bs_retail.summary["avg_fps"],
            "retail_p1": bs_retail.summary["p1_low_fps"],
            "mt_fps": bs_mt.summary["avg_fps"],
            "mt_p1": bs_mt.summary["p1_low_fps"],
            "opti_fps": bs_opti_mt.summary["avg_fps"],
            "opti_p1": bs_opti_mt.summary["p1_low_fps"],
            "metrics": "DC -36%  ·  CPU -62%",
        },
        {
            "name": "OPERATION FALCON",
            "note": "AAS 128 · Forest canopy & rail push",
            "retail_fps": 96.3,
            "retail_p1": 81.4,
            "mt_fps": 164.0,
            "mt_p1": 124.5,
            "opti_fps": 206.4,
            "opti_p1": 152.8,
            "metrics": "DC -46%  ·  CPU -64%",
        },
    ]
    render_outro_frame(buf, outro_rows, progress=1.0, fade=1.0)
    cairo.ImageSurface.create_for_data(buf, cairo.FORMAT_RGB24, W, H).write_to_png(str(pdir / "99_outro_1440p.png"))

    print(f"[showcase] Wrote 4 preliminary 1440p PNG previews to {pdir}")
    return 0


def load_manifest(manifest_path: Path) -> tuple[list[SegmentSpec], list[dict[str, Any]]]:
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    segments: list[SegmentSpec] = []
    outro_rows: list[dict[str, Any]] = []

    for item in data["segments"]:
        ret_dir = (REPO_ROOT / item["retail_dir"]).resolve()
        mt_dir = (REPO_ROOT / item["retail_mt_dir"]).resolve()
        opt_dir = (REPO_ROOT / item["opti_mt_dir"]).resolve()
        vid_mp4 = (REPO_ROOT / item["video_mp4"]).resolve()
        split_mp4 = (REPO_ROOT / item["split_base_mp4"]).resolve() if item.get("split_base_mp4") else None

        segments.append(
            SegmentSpec(
                map_id=item["map_id"],
                title=item["title"],
                layer_tag=item.get("layer_tag", "100P BATTLE HOTZONE"),
                subtitle=item.get("subtitle", "1440p60 HIGH  ·  30s FLYOVER"),
                transition_sub=item.get("transition_sub", "30-Second Hotzone Battle Flyover"),
                video_mp4=vid_mp4,
                split_base_mp4=split_mp4,
                retail_dir=ret_dir,
                retail_mt_dir=mt_dir,
                opti_mt_dir=opt_dir,
                video_offset=int(item.get("video_offset", 0)),
                split_base_offset=int(item.get("split_base_offset", 0)),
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
                "metrics": f"DC -{dc_d:.0f}%  ·  CPU -{cpu_d:.0f}%",
            }
        )
    return segments, outro_rows


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1440p60 PR:BF2 triple-comparison hotzone showcase video")
    ap.add_argument("--manifest", default=None, help="JSON manifest specifying 30s hotzone clips & triple telemetry dirs")
    ap.add_argument("--out", default=str(REPO_ROOT / "bench" / "videos" / "prbf2_hotzone_showcase_1440p60.mp4"))
    ap.add_argument("--crf", type=int, default=16)
    ap.add_argument("--preset", default="medium")
    ap.add_argument("--right-graph", choices=("fps", "cpu", "dc"), default="fps", help="Secondary right-hand telemetry graph")
    ap.add_argument("--preview-dir", default=None, help="Render preliminary 1440p PNG test frames instead of MP4")
    ap.add_argument("--split-preview", action="store_true", help="Enable 50/50 split-screen seam in preview frame")
    args = ap.parse_args()

    if args.preview_dir:
        return render_design_previews(Path(args.preview_dir), right_graph=args.right_graph, split_preview=args.split_preview)

    if not args.manifest:
        print("Error: --manifest is required for full video rendering (or pass --preview-dir for design previews).", file=sys.stderr)
        return 2

    segments, outro_rows = load_manifest(Path(args.manifest))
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
    print(f"[showcase] Encoding -> {out_path} ({W}x{H} @ {FPS}fps, CRF {args.crf}, preset {args.preset})")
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
        # 1. Intro slate (3.5s = 210 frames)
        intro_n = 210
        for i in range(intro_n):
            fade = min(1.0, i / 20.0, (intro_n - 1 - i) / 20.0)
            render_intro_slate(
                frame_buf,
                eyebrow="PROJECT REALITY: BF2  //  REFRACTOR 2 ENGINE",
                title="HOTZONE PERFORMANCE SHOWCASE",
                subtitle="30-Second 100-Player Battle Flyovers  ·  1440p60 High  ·  Triple Telemetry Comparison",
                tier_cards=[
                    ("TIER 01 // BASELINE", "RETAIL", "Unmodified PR:BF2 retail engine & map assets", C_RETAIL),
                    ("TIER 02 // RUNTIME", "RETAIL + MT", "Multithreaded renderer + engine fixes on stock assets", C_RETAIL_MT),
                    ("TIER 03 // FULL STACK", "OPTI + MT", "Offline asset optimization + MT + engine fixes", C_OPTI_MT),
                ],
                footer="100% RETAIL PRBF2.EXE COMPATIBLE   ·   ZERO GAMEPLAY OR VISUAL REGRESSIONS   ·   ZERO-OVERLAY TELEMETRY",
                fade=fade,
            )
            write_frame()

        # 2. Hotzone flyover segments (30s each by default)
        for seg_idx, spec in enumerate(segments):
            trans_n = 120
            for i in range(trans_n):
                fade = min(1.0, i / 18.0, (trans_n - 1 - i) / 18.0)
                render_intro_slate(
                    frame_buf,
                    eyebrow=f"HOTZONE {seg_idx + 1:02d} / {len(segments):02d}  //  {spec.layer_tag}",
                    title=spec.title,
                    subtitle=spec.transition_sub,
                    tier_cards=[],
                    footer=f"{spec.duration_sec:.0f}-SECOND 1440p60 FLYOVER   ·   RETAIL  vs.  RETAIL + MT  vs.  OPTI + MT",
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

            cmask = detect_cursor_mask(spec.video_mp4)
            if cmask is not None:
                print(f"[showcase] {spec.map_id}: cleaning {int(cmask[4].sum())} static center-cursor px", flush=True)

            r_main = open_video_reader(spec.video_mp4, skip_frames=spec.video_offset)
            r_split = open_video_reader(spec.split_base_mp4, skip_frames=spec.split_base_offset) if spec.split_base_mp4 else None
            try:
                seg_frames = 0
                for f_idx in range(n_seg_frames):
                    raw_m = read_raw_frame(r_main, nbytes)
                    if raw_m is None:
                        break
                    arr_m = np.frombuffer(raw_m, dtype=np.uint8).reshape((H, W, 4))
                    arr_s = None
                    if r_split is not None:
                        raw_s = read_raw_frame(r_split, nbytes)
                        if raw_s is None:
                            break
                        arr_s = np.frombuffer(raw_s, dtype=np.uint8).reshape((H, W, 4))
                    fade = min(1.0, f_idx / 24.0, (n_seg_frames - 1 - f_idx) / 24.0)
                    composite_triple_frame(
                        frame_buf,
                        main_frame=arr_m,
                        split_base_frame=arr_s,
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
                        cursor_mask=cmask,
                    )
                    write_frame()
                    seg_frames += 1
                    if seg_frames % 300 == 0:
                        print(f"[showcase] {spec.map_id}: {seg_frames}/{n_seg_frames} frames composited", flush=True)
                print(f"[showcase] {spec.map_id}: finished {seg_frames} frames", flush=True)
            finally:
                for p in (r_main, r_split):
                    if p is not None:
                        if p.stdout:
                            p.stdout.close()
                        p.wait()

        # 3. Outro summary (7.0s = 420 frames)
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
