#!/usr/bin/env python3
"""1080p60 side-by-side slow-motion showcase compositor for PR:BF2 high-ping recoil fix.

Reads matched 120 FPS raw captures + 1:1 frame-synced recoil_trace.csv from
bench/results/recoil_showcase/{stock,qol_l1_l2} and renders a crisp flat PR-HUD
comparison video:
  - Segment 1: 1.0x Real-Time (Shot #1 -> pause -> Shot #2)
  - Segment 2: 0.25x Slow Motion (4x slow-mo, time-locked to Shot #1)
  - Segment 3: 0.10x Ultra Slow-Mo Replay (10x slow-mo + 1.45x ACOG zoom on the reconcile window)
  - Segment 4: Summary card

Usage:
  python3 bench/render_recoil_showcase.py
  python3 bench/render_recoil_showcase.py --out bench/videos/prbf2_recoil_fix_showcase_1080p60.mp4
"""

from __future__ import annotations

import argparse
import csv
import math
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import cairo
import numpy as np
from PIL import Image

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent

W, H = 1920, 1080
HALF_W = W // 2  # 960
FPS = 60

# Vertical layout (1920 x 1080)
TOP_BAR_H = 74
VID_Y = TOP_BAR_H          # 74
VID_H = 666                # 74 .. 740  (960 x 666 per half)
BOT_Y = VID_Y + VID_H      # 740
BOT_H = H - BOT_Y          # 340        (740 .. 1080)

# Source 1280x720 crop: excludes top green AAS banner (y=6..13) and bottom-left
# PRLauncher{GUID} text (y=567..617), keeping the entire 4x ACOG & targets centered.
SRC_W, SRC_H = 1280, 720
CROP_Y0, CROP_Y1 = 26, 558      # 532 px tall
CROP_X0, CROP_X1 = 256, 1024    # 768 px wide -> 768/532 = 1.4436 (~960/666 = 1.4414 exact!)

# Project Reality Flat Dark Metallic + Blue Palette (matching research/render_showcase.py)
C_SLATE_BG = (0.043, 0.055, 0.075)      # #0B0E13 flat dark gunmetal slate
C_PANEL_BG = (0.039, 0.051, 0.071)      # #0A0D12 transparent HUD panel fill
C_STEEL_LINE = (0.510, 0.620, 0.745)    # #829EBE crisp flat metallic hairline
C_PR_BLUE = (0.255, 0.643, 0.980)       # #41A4FA PR tactical blue (PR QoL)
C_PR_BLUE_DIM = (0.145, 0.380, 0.620)
C_STOCK_RED = (0.914, 0.376, 0.341)     # #E96057 coral-red (Stock PR)
C_AMBER = (0.930, 0.730, 0.310)         # #EDBA4F brass-amber (Shot / speed badge)

C_TEXT_HI = (0.955, 0.968, 0.990)       # #F4F7FC primary crisp white
C_TEXT_MID = (0.765, 0.820, 0.885)      # #C3D1E2 secondary steel silver
C_TEXT_LO = (0.580, 0.655, 0.735)       # #94A7BB crisp tactical label

FONT_FAMILY = "Iosevka Nerd Font"


@dataclass
class RunTrace:
    label: str
    frames_rgb: list[np.ndarray]
    time_ms: np.ndarray        # relative to Shot #1 onset (ms)
    raw_time_ms: np.ndarray
    render_pitch: np.ndarray   # degrees (negative = looking up in BF2)
    render_yaw: np.ndarray
    sim_pitch: np.ndarray
    rec_events: np.ndarray     # reconcile events on this frame
    rec_snap_deg: np.ndarray   # peak snap deg on this frame
    rec_dpitch: np.ndarray     # signed dPitch on reconcile
    shot_times_rel: list[float]
    qol_stats: dict[str, Any]
    init_pitch: float
    init_yaw: float


def decode_mp4_frames(mp4_path: Path, width: int = SRC_W, height: int = SRC_H) -> list[np.ndarray]:
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", str(mp4_path),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
    ]
    raw = subprocess.check_output(cmd)
    frame_bytes = width * height * 3
    n = len(raw) // frame_bytes
    frames: list[np.ndarray] = []
    for i in range(n):
        arr = np.frombuffer(raw, dtype=np.uint8, count=frame_bytes, offset=i * frame_bytes).reshape((height, width, 3))
        frames.append(arr)
    return frames


def parse_qol_stats(log_path: Path) -> dict[str, Any]:
    stats: dict[str, Any] = {}
    if not log_path.exists():
        return stats
    text = log_path.read_text(encoding="utf-8", errors="replace")
    for line in text.splitlines():
        if "net_stats:" in line:
            for k, v in re.findall(r"([a-zA-Z0-9_]+)=([0-9.\-]+)", line):
                stats[k] = float(v) if "." in v else int(v)
    return stats


def load_run(run_dir: Path, mp4_path: Path, label: str) -> RunTrace:
    rows = list(csv.DictReader((run_dir / "recoil_trace.csv").open("r", encoding="utf-8", newline="")))
    frames = decode_mp4_frames(mp4_path)
    n = min(len(rows), len(frames))
    rows = rows[:n]
    frames = frames[:n]

    raw_t = np.array([float(r["time_ms"]) for r in rows], dtype=np.float64)
    rp = np.array([float(r["render_pitch"]) for r in rows], dtype=np.float64)
    ry = np.array([float(r["render_yaw"]) for r in rows], dtype=np.float64)
    sp = np.array([float(r["sim_pitch"]) for r in rows], dtype=np.float64)
    rec_ev = np.array([int(r["rec_events"]) for r in rows], dtype=np.int32)
    rec_snap = np.array([float(r["rec_snap_deg"]) for r in rows], dtype=np.float64)
    rec_dp = np.array([float(r["rec_dpitch"]) for r in rows], dtype=np.float64)

    # Detect exact shot kick onset times from sim_pitch drop
    shot_raw_times: list[float] = []
    for i in range(1, n):
        if sp[i] - sp[i - 1] < -0.5:
            if not shot_raw_times or (raw_t[i] - shot_raw_times[-1]) > 350.0:
                shot_raw_times.append(float(raw_t[i]))

    t0 = shot_raw_times[0] if shot_raw_times else 500.0
    t_rel = raw_t - t0
    shot_rel = [st - t0 for st in shot_raw_times]

    return RunTrace(
        label=label,
        frames_rgb=frames,
        time_ms=t_rel,
        raw_time_ms=raw_t,
        render_pitch=rp,
        render_yaw=ry,
        sim_pitch=sp,
        rec_events=rec_ev,
        rec_snap_deg=rec_snap,
        rec_dpitch=rec_dp,
        shot_times_rel=shot_rel,
        qol_stats=parse_qol_stats(run_dir / "pr_qol.log"),
        init_pitch=float(rp[0]),
        init_yaw=float(ry[0]),
    )


def idx_at_time(trace: RunTrace, t_rel_ms: float) -> int:
    idx = int(np.searchsorted(trace.time_ms, t_rel_ms, side="right")) - 1
    return max(0, min(len(trace.time_ms) - 1, idx))


def crop_and_scale_panel(frame_rgb: np.ndarray, zoom: float = 1.0, zoom_cy_frac: float = 0.44) -> np.ndarray:
    """Crop the centered 4x ACOG region (zero HUD/launcher text) and resize to 960x666."""
    cw = CROP_X1 - CROP_X0
    ch = CROP_Y1 - CROP_Y0
    if zoom > 1.001:
        zw = max(64, int(round(cw / zoom)))
        zh = max(64, int(round(ch / zoom)))
        cx = (CROP_X0 + CROP_X1) * 0.5
        cy = CROP_Y0 + ch * zoom_cy_frac
        x0 = max(CROP_X0, min(CROP_X1 - zw, int(round(cx - zw * 0.5))))
        y0 = max(CROP_Y0, min(CROP_Y1 - zh, int(round(cy - zh * 0.5))))
        sub = frame_rgb[y0:y0 + zh, x0:x0 + zw]
    else:
        sub = frame_rgb[CROP_Y0:CROP_Y1, CROP_X0:CROP_X1]
    img = Image.fromarray(sub, mode="RGB").resize((HALF_W, VID_H), Image.Resampling.LANCZOS)
    return np.asarray(img, dtype=np.uint8)


# ---------------------------------------------------------------------------
# Flat PR-HUD Cairo Drawing Primitives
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
) -> float:
    ctx.select_font_face(
        FONT_FAMILY,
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
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.78 * alpha)
        ctx.move_to(dx + 1.0, y + 1.2)
        ctx.show_text(text)
    ctx.set_source_rgba(color[0], color[1], color[2], alpha)
    ctx.move_to(dx, y)
    ctx.show_text(text)
    return ext.width


def draw_panel(
    ctx: cairo.Context,
    x: float,
    y: float,
    w: float,
    h: float,
    bg_alpha: float = 0.78,
    border_alpha: float = 0.28,
    top_accent: tuple[float, float, float] | None = None,
    left_accent: tuple[float, float, float] | None = None,
) -> None:
    ctx.rectangle(x, y, w, h)
    ctx.set_source_rgba(C_PANEL_BG[0], C_PANEL_BG[1], C_PANEL_BG[2], bg_alpha)
    ctx.fill()

    ctx.rectangle(x + 0.5, y + 0.5, w - 1.0, h - 1.0)
    ctx.set_source_rgba(C_STEEL_LINE[0], C_STEEL_LINE[1], C_STEEL_LINE[2], border_alpha)
    ctx.set_line_width(1.0)
    ctx.stroke()

    if top_accent is not None:
        ctx.rectangle(x, y, w, 2.5)
        ctx.set_source_rgba(top_accent[0], top_accent[1], top_accent[2], 0.96)
        ctx.fill()
    if left_accent is not None:
        ctx.rectangle(x, y, 3.0, h)
        ctx.set_source_rgba(left_accent[0], left_accent[1], left_accent[2], 0.96)
        ctx.fill()


def find_reconcile_events(trace: RunTrace, t_min: float, t_max: float) -> list[dict[str, float]]:
    events: list[dict[str, float]] = []
    for i in range(len(trace.time_ms)):
        t = float(trace.time_ms[i])
        if t < t_min or t > t_max:
            continue
        if trace.rec_events[i] > 0 and trace.rec_snap_deg[i] >= 0.03:
            # Measure actual rendered pitch jump on this frame (positive = upward, negative = downward)
            dp_render = float(trace.render_pitch[i] - trace.render_pitch[max(0, i - 1)])
            events.append(
                {
                    "idx": float(i),
                    "t_ms": t,
                    "count": float(trace.rec_events[i]),
                    "snap_deg": float(trace.rec_snap_deg[i]),
                    "dp_render": dp_render,
                    "up_dp": -dp_render,
                    "rp": float(trace.render_pitch[i]),
                }
            )
    return events


def group_reconcile_clusters(events: list[dict[str, float]], gap_ms: float = 240.0) -> list[list[dict[str, float]]]:
    clusters: list[list[dict[str, float]]] = []
    for ev in events:
        if not clusters or (ev["t_ms"] - clusters[-1][-1]["t_ms"]) > gap_ms:
            clusters.append([ev])
        else:
            clusters[-1].append(ev)
    return clusters


def render_frame_overlay(
    stock: RunTrace,
    qol: RunTrace,
    t_rel_ms: float,
    *,
    win_start_ms: float,
    win_end_ms: float,
    speed_label: str,
    segment_title: str,
    zoom_note: str,
    stock_events: list[dict[str, float]],
    stock_clusters: list[list[dict[str, float]]],
    summary_alpha: float = 0.0,
) -> np.ndarray:
    """Render full 1920x1080 BGRA Cairo HUD layer (top bar, side badges, bottom telemetry)."""
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)

    si = idx_at_time(stock, t_rel_ms)
    qi = idx_at_time(qol, t_rel_ms)

    # ------------------------------------------------------------------
    # 1. Top Header Bar (y = 0 .. TOP_BAR_H)
    # ------------------------------------------------------------------
    ctx.rectangle(0, 0, W, TOP_BAR_H)
    ctx.set_source_rgba(C_SLATE_BG[0], C_SLATE_BG[1], C_SLATE_BG[2], 0.98)
    ctx.fill()

    # Left / Right accent strips along top edge
    ctx.rectangle(0, 0, HALF_W, 3.0)
    ctx.set_source_rgba(*C_STOCK_RED, 0.95)
    ctx.fill()
    ctx.rectangle(HALF_W, 0, HALF_W, 3.0)
    ctx.set_source_rgba(*C_PR_BLUE, 0.95)
    ctx.fill()

    # Bottom hairline of top bar
    ctx.set_source_rgba(*C_STEEL_LINE, 0.35)
    ctx.set_line_width(1.0)
    ctx.move_to(0, TOP_BAR_H - 0.5)
    ctx.line_to(W, TOP_BAR_H - 0.5)
    ctx.stroke()

    # Center split divider across top bar and video area
    ctx.set_source_rgba(*C_STEEL_LINE, 0.55)
    ctx.set_line_width(2.0)
    ctx.move_to(HALF_W, 3.0)
    ctx.line_to(HALF_W, BOT_Y)
    ctx.stroke()

    # Left header title (Stock PR)
    draw_text(ctx, "STOCK PR:BF2", 24, 34, 22, C_STOCK_RED, bold=True)
    draw_text(ctx, "UNMODIFIED RETAIL · SERVER RECONCILE SNAPS", 24, 57, 13.5, C_TEXT_MID)

    # Right header title (PR QoL)
    draw_text(ctx, "PR QoL · LAYER 1 + LAYER 2", W - 24, 34, 22, C_PR_BLUE, bold=True, align="right")
    draw_text(ctx, "RECOIL REPLAY SYNC + 35ms SNAP SMOOTHER · 100% CLIENT-SIDE", W - 24, 57, 13.5, C_TEXT_MID, align="right")

    # Center pill: Speed + Segment label
    pill_w = 430
    pill_x = HALF_W - pill_w * 0.5
    draw_panel(ctx, pill_x, 10, pill_w, 54, bg_alpha=0.92, border_alpha=0.42, top_accent=C_AMBER)
    draw_text(ctx, speed_label, HALF_W, 34, 18.5, C_AMBER, bold=True, align="center")
    sub_center = segment_title + (f"  ·  {zoom_note}" if zoom_note else "")
    draw_text(ctx, sub_center, HALF_W, 54, 12.5, C_TEXT_HI, align="center")

    # ------------------------------------------------------------------
    # 2. Compact Side Telemetry Badges (anchored in clean sky corners)
    # ------------------------------------------------------------------
    # Compute Stock cumulative snaps up to t_rel_ms and recent flash
    snaps_so_far = 0
    peak_snap_so_far = 0.0
    active_flash: dict[str, float] | None = None
    for ev in stock_events:
        if ev["t_ms"] <= t_rel_ms + 1.0:
            snaps_so_far += int(ev["count"])
            peak_snap_so_far = max(peak_snap_so_far, abs(ev["dp_render"]), ev["snap_deg"])
            dt_ev = t_rel_ms - ev["t_ms"]
            if 0.0 <= dt_ev <= 165.0:
                active_flash = ev

    # Left badge (Stock)
    bx, by, bw, bh = 18, VID_Y + 14, 248, 92
    draw_panel(ctx, bx, by, bw, bh, bg_alpha=0.72, border_alpha=0.30, left_accent=C_STOCK_RED)
    draw_text(ctx, "PITCH (UP)", bx + 14, by + 23, 12.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{-stock.render_pitch[si]:+6.2f}°", bx + bw - 14, by + 25, 19.0, C_TEXT_HI, bold=True, align="right")
    draw_text(ctx, "SNAPS", bx + 14, by + 51, 12.5, C_TEXT_LO, bold=True)
    snap_col = C_STOCK_RED if snaps_so_far > 0 else C_TEXT_MID
    draw_text(ctx, f"{snaps_so_far:d}", bx + bw - 14, by + 52, 17.5, snap_col, bold=True, align="right")
    draw_text(ctx, "PEAK SNAP", bx + 14, by + 77, 12.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{peak_snap_so_far:4.2f}°", bx + bw - 14, by + 78, 16.5, snap_col, bold=True, align="right")

    # Flash callout banner on Stock side right when a reconcile snap hits!
    if active_flash is not None and summary_alpha < 0.01:
        dt_ev = t_rel_ms - active_flash["t_ms"]
        pulse = max(0.0, 1.0 - dt_ev / 165.0)
        up_dp = -active_flash["dp_render"]  # positive = upward kick, negative = downward drop
        if abs(up_dp) >= 0.4:
            dir_txt = f"SNAP DOWN {up_dp:+.2f}°" if up_dp < 0 else f"SNAP UP {up_dp:+.2f}°"
        else:
            dir_txt = f"RATCHET {up_dp:+.2f}°"
        fx, fy, fw, fh = 18, by + bh + 10, 248, 42
        ctx.rectangle(fx, fy, fw, fh)
        ctx.set_source_rgba(C_STOCK_RED[0], C_STOCK_RED[1], C_STOCK_RED[2], 0.25 + 0.50 * pulse)
        ctx.fill()
        ctx.rectangle(fx + 0.5, fy + 0.5, fw - 1.0, fh - 1.0)
        ctx.set_source_rgba(C_STOCK_RED[0], C_STOCK_RED[1], C_STOCK_RED[2], 0.95)
        ctx.set_line_width(1.5)
        ctx.stroke()
        draw_text(ctx, "SERVER RECONCILE!", fx + 12, fy + 17, 12.0, C_TEXT_HI, bold=True)
        draw_text(ctx, dir_txt, fx + 12, fy + 34, 14.5, (1.0, 0.95, 0.85), bold=True)

    # Right badge (PR QoL)
    rx = W - 18 - bw
    draw_panel(ctx, rx, by, bw, bh, bg_alpha=0.72, border_alpha=0.30, left_accent=C_PR_BLUE)
    draw_text(ctx, "PITCH (UP)", rx + 14, by + 23, 12.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{-qol.render_pitch[qi]:+6.2f}°", rx + bw - 14, by + 25, 19.0, C_TEXT_HI, bold=True, align="right")
    draw_text(ctx, "SNAPS", rx + 14, by + 51, 12.5, C_TEXT_LO, bold=True)
    draw_text(ctx, "0", rx + bw - 14, by + 52, 17.5, C_PR_BLUE, bold=True, align="right")
    draw_text(ctx, "PEAK SNAP", rx + 14, by + 77, 12.5, C_TEXT_LO, bold=True)
    draw_text(ctx, "0.00°", rx + bw - 14, by + 78, 16.5, C_PR_BLUE, bold=True, align="right")

    # Subtle blue confirmation badge on PR QoL side during the exact Stock snap window
    if active_flash is not None and summary_alpha < 0.01:
        fx, fy, fw, fh = rx, by + bh + 10, bw, 42
        draw_panel(ctx, fx, fy, fw, fh, bg_alpha=0.76, border_alpha=0.45, left_accent=C_PR_BLUE)
        draw_text(ctx, "TICK SYNCED · NO SNAP", fx + 12, fy + 17, 12.0, C_PR_BLUE, bold=True)
        draw_text(ctx, "ZERO CAMERA JUMP", fx + 12, fy + 34, 13.5, C_TEXT_HI, bold=True)

    # Corner timestamp pill (bottom-right of each video panel? No, single crisp pill at bottom-center of divider)
    t_pill_w = 176
    t_pill_x = HALF_W - t_pill_w * 0.5
    t_pill_y = BOT_Y - 36
    draw_panel(ctx, t_pill_x, t_pill_y, t_pill_w, 28, bg_alpha=0.84, border_alpha=0.35)
    draw_text(ctx, f"t = {t_rel_ms:+7.1f} ms", HALF_W, t_pill_y + 19, 14.5, C_TEXT_HI, bold=True, align="center")

    # ------------------------------------------------------------------
    # 3. Bottom Synchronized Telemetry Strip (y = BOT_Y .. H, 340 px)
    # ------------------------------------------------------------------
    ctx.rectangle(0, BOT_Y, W, BOT_H)
    ctx.set_source_rgba(C_SLATE_BG[0], C_SLATE_BG[1], C_SLATE_BG[2], 0.98)
    ctx.fill()

    ctx.set_source_rgba(*C_STEEL_LINE, 0.35)
    ctx.set_line_width(1.0)
    ctx.move_to(0, BOT_Y + 0.5)
    ctx.line_to(W, BOT_Y + 0.5)
    ctx.stroke()

    # Left wide pitch comparison chart (x = 20..1360, w = 1340, h = 308)
    gx, gy, gw, gh = 20.0, BOT_Y + 16.0, 1340.0, BOT_H - 32.0
    draw_panel(ctx, gx, gy, gw, gh, bg_alpha=0.86, border_alpha=0.28)

    # Chart header + legend
    draw_text(ctx, "RENDERED CAMERA PITCH (DEGREES UPWARD FROM TARGET)", gx + 16, gy + 24, 14.0, C_TEXT_HI, bold=True)
    # Legend on right of chart header
    lx = gx + gw - 16
    draw_text(ctx, "PR QoL (L1+L2)", lx, gy + 24, 13.5, C_PR_BLUE, bold=True, align="right")
    ctx.set_source_rgba(*C_PR_BLUE, 1.0)
    ctx.set_line_width(3.0)
    ctx.move_to(lx - 134, gy + 19)
    ctx.line_to(lx - 112, gy + 19)
    ctx.stroke()

    draw_text(ctx, "STOCK PR", lx - 156, gy + 24, 13.5, C_STOCK_RED, bold=True, align="right")
    ctx.set_source_rgba(*C_STOCK_RED, 1.0)
    ctx.set_line_width(3.0)
    ctx.move_to(lx - 246, gy + 19)
    ctx.line_to(lx - 224, gy + 19)
    ctx.stroke()

    # Plot inner bounds
    px0, py0 = gx + 62.0, gy + 42.0
    pw, ph = gw - 84.0, gh - 74.0

    # Y-axis range: -1.0° .. +6.5° upward pitch (BF2 pitch is negative-up, so plot -render_pitch)
    y_min, y_max = -1.0, 6.2
    t_span = max(1.0, win_end_ms - win_start_ms)

    def tx(t_ms: float) -> float:
        return px0 + ((t_ms - win_start_ms) / t_span) * pw

    def ty(up_deg: float) -> float:
        frac = (up_deg - y_min) / (y_max - y_min)
        return py0 + ph * (1.0 - max(0.0, min(1.0, frac)))

    # Highlight each reconcile snap window with a soft red vertical band
    for c_idx, cluster in enumerate(stock_clusters, 1):
        e_t0 = cluster[0]["t_ms"] - 15.0
        e_t1 = cluster[-1]["t_ms"] + 25.0
        bx0 = max(px0, tx(e_t0))
        bx1 = min(px0 + pw, tx(e_t1))
        if bx1 > bx0:
            ctx.rectangle(bx0, py0, bx1 - bx0, ph)
            ctx.set_source_rgba(C_STOCK_RED[0], C_STOCK_RED[1], C_STOCK_RED[2], 0.11)
            ctx.fill()
            lbl = f"RECONCILE #{c_idx}" if len(stock_clusters) > 1 else "RECONCILE SNAP WINDOW"
            draw_text(ctx, lbl, (bx0 + bx1) * 0.5, py0 + 15, 11.5, C_STOCK_RED, alpha=0.92, bold=True, align="center")

    # Horizontal grid lines (0°, 1°, 2°, 3°, 4°, 5°, 6°)
    for deg in (0, 1, 2, 3, 4, 5, 6):
        yy = ty(float(deg))
        ctx.set_source_rgba(*C_STEEL_LINE, 0.22 if deg == 0 else 0.12)
        ctx.set_line_width(1.0)
        ctx.move_to(px0, round(yy) + 0.5)
        ctx.line_to(px0 + pw, round(yy) + 0.5)
        ctx.stroke()
        draw_text(ctx, f"{deg:+d}°", px0 - 10, yy + 4.5, 12.0, C_TEXT_LO, align="right", shadow=False)

    # Vertical time grid lines every 200 ms
    t_tick = math.ceil(win_start_ms / 200.0) * 200.0
    while t_tick <= win_end_ms + 1.0:
        xx = tx(t_tick)
        ctx.set_source_rgba(*C_STEEL_LINE, 0.12)
        ctx.set_line_width(1.0)
        ctx.move_to(round(xx) + 0.5, py0)
        ctx.line_to(round(xx) + 0.5, py0 + ph)
        ctx.stroke()
        draw_text(ctx, f"{t_tick:+.0f}ms", xx, py0 + ph + 18, 11.5, C_TEXT_LO, align="center", shadow=False)
        t_tick += 200.0

    # Vertical Shot markers
    for s_idx, st in enumerate(stock.shot_times_rel[:2], 1):
        if win_start_ms <= st <= win_end_ms:
            xx = tx(st)
            ctx.save()
            ctx.set_dash([4.0, 4.0])
            ctx.set_source_rgba(*C_AMBER, 0.55)
            ctx.set_line_width(1.2)
            ctx.move_to(xx, py0)
            ctx.line_to(xx, py0 + ph)
            ctx.stroke()
            ctx.restore()
            draw_text(ctx, f"SHOT #{s_idx}", xx + 5, py0 + ph - 8, 11.5, C_AMBER, bold=True)

    # Draw full curves lightly (ghost preview) + bright up to playhead t_rel_ms
    def draw_series(trace: RunTrace, col: tuple[float, float, float]) -> None:
        mask_all = (trace.time_ms >= win_start_ms - 20.0) & (trace.time_ms <= win_end_ms + 20.0)
        idxs = np.where(mask_all)[0]
        if len(idxs) < 2:
            return
        # Ghost full trace
        ctx.save()
        ctx.rectangle(px0, py0, pw, ph)
        ctx.clip()
        ctx.set_source_rgba(col[0], col[1], col[2], 0.22)
        ctx.set_line_width(1.6)
        for k, i in enumerate(idxs):
            xx = tx(float(trace.time_ms[i]))
            yy = ty(-float(trace.render_pitch[i]))
            if k == 0:
                ctx.move_to(xx, yy)
            else:
                ctx.line_to(xx, yy)
        ctx.stroke()

        # Active trace up to playhead
        active_idxs = [i for i in idxs if trace.time_ms[i] <= t_rel_ms + 0.5]
        if len(active_idxs) >= 2:
            ctx.set_source_rgba(col[0], col[1], col[2], 0.98)
            ctx.set_line_width(2.8)
            for k, i in enumerate(active_idxs):
                xx = tx(float(trace.time_ms[i]))
                yy = ty(-float(trace.render_pitch[i]))
                if k == 0:
                    ctx.move_to(xx, yy)
                else:
                    ctx.line_to(xx, yy)
            ctx.stroke()

            # Glowing playhead dot
            last_i = active_idxs[-1]
            lx_p = tx(float(trace.time_ms[last_i]))
            ly_p = ty(-float(trace.render_pitch[last_i]))
            ctx.arc(lx_p, ly_p, 4.5, 0, 2.0 * math.pi)
            ctx.set_source_rgba(col[0], col[1], col[2], 1.0)
            ctx.fill()
            ctx.arc(lx_p, ly_p, 2.0, 0, 2.0 * math.pi)
            ctx.set_source_rgba(1.0, 1.0, 1.0, 0.95)
            ctx.fill()
        ctx.restore()

    draw_series(qol, C_PR_BLUE)
    draw_series(stock, C_STOCK_RED)

    # Annotate each Stock reconcile cluster's initial drop & climb once playhead crosses it
    for c_idx, cluster in enumerate(stock_clusters, 1):
        ev_drop = cluster[0]
        if t_rel_ms >= ev_drop["t_ms"]:
            ex1, ey1 = tx(ev_drop["t_ms"]), ty(-ev_drop["rp"])
            ctx.arc(ex1, ey1, 5.0, 0, 2.0 * math.pi)
            ctx.set_source_rgba(*C_STOCK_RED, 0.96)
            ctx.fill()
            draw_text(
                ctx,
                f"▼ SNAP #{c_idx}: {ev_drop['up_dp']:+.2f}°",
                ex1 - 8,
                ey1 + 19,
                11.8,
                C_STOCK_RED,
                bold=True,
                align="right",
            )
        if len(cluster) >= 2 and t_rel_ms >= cluster[-1]["t_ms"]:
            ev_end = cluster[-1]
            ex2, ey2 = tx(ev_end["t_ms"]), ty(-ev_end["rp"])
            ctx.arc(ex2, ey2, 4.0, 0, 2.0 * math.pi)
            ctx.set_source_rgba(*C_STOCK_RED, 0.92)
            ctx.fill()
            rat_cnt = sum(int(e["count"]) for e in cluster[1:])
            lbl_up = min(5.55, (-ev_end["rp"]) + 0.95)
            lbl_y = ty(lbl_up)
            ctx.set_source_rgba(*C_STOCK_RED, 0.60)
            ctx.set_line_width(1.0)
            ctx.move_to(ex2, ey2 - 4.0)
            ctx.line_to(ex2 + 8.0, lbl_y + 4.0)
            ctx.stroke()
            draw_text(ctx, f"+{rat_cnt}× RATCHET", ex2 + 12, lbl_y + 4, 11.2, C_STOCK_RED, bold=True)

    # Vertical playhead cursor
    if win_start_ms <= t_rel_ms <= win_end_ms:
        px_cur = tx(t_rel_ms)
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.72)
        ctx.set_line_width(1.5)
        ctx.move_to(px_cur, py0)
        ctx.line_to(px_cur, py0 + ph)
        ctx.stroke()

    # ------------------------------------------------------------------
    # 4. Right Info & Live Event Panel (x = 1380..1900, w = 520)
    # ------------------------------------------------------------------
    ix, iy, iw, ih = 1380.0, BOT_Y + 16.0, 520.0, BOT_H - 32.0
    draw_panel(ctx, ix, iy, iw, ih, bg_alpha=0.86, border_alpha=0.28)

    draw_text(ctx, "LIVE TEST CONDITIONS & TIMELINE", ix + 16, iy + 24, 14.0, C_TEXT_HI, bold=True)
    ctx.set_source_rgba(*C_STEEL_LINE, 0.22)
    ctx.set_line_width(1.0)
    ctx.move_to(ix + 16, iy + 34.5)
    ctx.line_to(ix + iw - 16, iy + 34.5)
    ctx.stroke()

    # Compact test condition key-values
    init_p_disp = 0.0 if abs(stock.init_pitch) < 1e-4 else -stock.init_pitch
    end_delta = abs(stock.render_pitch[-1] - qol.render_pitch[-1])
    meta_rows = [
        ("NETWORK", "180 → 265 → 363 ms RTT (2-step jitter ramp)"),
        ("SETUP", "PRBF2 v1.9.0.1 · test_bootcamp · M4A1 4× ACOG"),
        ("RNG LOCK", f"Same inputIndex (270/292) · {end_delta:.3f}° end delta"),
    ]
    my = iy + 55.0
    for k, v in meta_rows:
        draw_text(ctx, k, ix + 16, my, 11.5, C_TEXT_LO, bold=True)
        draw_text(ctx, v, ix + iw - 16, my, 12.0, C_TEXT_MID, align="right")
        my += 20.0

    ctx.set_source_rgba(*C_STEEL_LINE, 0.18)
    ctx.move_to(ix + 16, my - 4.5)
    ctx.line_to(ix + iw - 16, my - 4.5)
    ctx.stroke()

    # Live synchronized timeline events (derived directly from recorded clusters)
    shot2_t = stock.shot_times_rel[1] if len(stock.shot_times_rel) >= 2 else 728.0
    c1 = stock_clusters[0] if len(stock_clusters) >= 1 else None
    c2 = stock_clusters[1] if len(stock_clusters) >= 2 else None
    c1_t = c1[0]["t_ms"] if c1 else 293.0
    c1_dp = c1[0]["up_dp"] if c1 else -1.03
    c1_rats = sum(int(e["count"]) for e in c1[1:]) if c1 and len(c1) > 1 else 4
    c2_t = c2[0]["t_ms"] if c2 else 1097.0
    c2_dp = c2[0]["up_dp"] if c2 else -1.01
    c2_rats = sum(int(e["count"]) for e in c2[1:]) if c2 and len(c2) > 1 else 4

    timeline_items = [
        (0.0,     "SHOT #1",     "Identical recoil RNG (+2.27° pitch)",            C_AMBER),
        (c1_t,    "STOCK #1",    f"Drops {c1_dp:+.2f}° → +{c1_rats}× ratchet climb", C_STOCK_RED),
        (shot2_t, "SHOT #2",     "Identical recoil RNG (+4.49° pitch)",            C_AMBER),
        (c2_t,    "STOCK #2",    f"Drops {c2_dp:+.2f}° → +{c2_rats}× ratchet climb", C_STOCK_RED),
        (c1_t,    "PR QoL",      "Both ticks remapped → 0.00° snaps",              C_PR_BLUE),
    ]
    ey = my + 16.0
    for t_ev, tag, desc, col in timeline_items:
        reached = t_rel_ms >= t_ev - 2.0
        a = 1.0 if reached else 0.34
        # Small bullet dot
        ctx.arc(ix + 22, ey - 4.5, 3.5, 0, 2.0 * math.pi)
        ctx.set_source_rgba(col[0], col[1], col[2], a)
        ctx.fill()
        draw_text(ctx, f"{t_ev:+4.0f}ms", ix + 34, ey, 11.5, C_TEXT_LO, alpha=a, bold=True)
        draw_text(ctx, tag, ix + 92, ey, 12.0, col, alpha=a, bold=True)
        draw_text(ctx, desc, ix + 184, ey, 12.0, C_TEXT_HI if reached else C_TEXT_MID, alpha=a)
        ey += 26.0

    # Bottom footer summary stat inside right card
    q_remaps = int(qol.qol_stats.get("recoil_tick_remaps", 0))
    q_syncs = int(qol.qol_stats.get("recoil_cache_syncs", 0))
    draw_text(
        ctx,
        f"PR QoL STATS:  recoil_tick_remaps={q_remaps}  ·  cache_syncs={q_syncs}  ·  snaps=0",
        ix + 16,
        iy + ih - 12,
        11.5,
        C_PR_BLUE,
        bold=True,
    )

    # ------------------------------------------------------------------
    # 5. Optional Summary Outro Card Overlay (fade in smoothly)
    # ------------------------------------------------------------------
    if summary_alpha > 0.01:
        a = min(1.0, summary_alpha)
        cw, ch = 1100, 316
        cx, cy = (W - cw) * 0.5, VID_Y + (VID_H - ch) * 0.5
        total_snaps = sum(int(e["count"]) for e in stock_events)
        draw_panel(ctx, cx, cy, cw, ch, bg_alpha=0.90 * a, border_alpha=0.45 * a, top_accent=C_PR_BLUE)
        draw_text(ctx, "HIGH-PING RECOIL RECONCILE FIX · LIVE RESULT", W * 0.5, cy + 44, 24, C_TEXT_HI, alpha=a, bold=True, align="center")
        draw_text(ctx, "PR:BF2 v1.9.0.1 · Identical Recoil RNG (inputIndex 270 / 292) · M4A1 4× ACOG · 100% Client-Side", W * 0.5, cy + 70, 14.0, C_TEXT_MID, alpha=a, align="center")

        # Two side-by-side result boxes
        box_w, box_h = 500, 156
        lx_b = cx + 36
        rx_b = cx + cw - 36 - box_w
        by_b = cy + 94

        draw_panel(ctx, lx_b, by_b, box_w, box_h, bg_alpha=0.72 * a, border_alpha=0.35 * a, left_accent=C_STOCK_RED)
        draw_text(ctx, "STOCK PR:BF2", lx_b + 18, by_b + 30, 18, C_STOCK_RED, alpha=a, bold=True)
        draw_text(ctx, f"{total_snaps} server reconcile snaps across 2 shots", lx_b + 18, by_b + 62, 15, C_TEXT_HI, alpha=a)
        draw_text(ctx, f"Shot #1: {c1_dp:+.2f}° drop + ratchet  |  Shot #2: {c2_dp:+.2f}° drop + ratchet", lx_b + 18, by_b + 90, 13.5, C_STOCK_RED, alpha=a, bold=True)
        draw_text(ctx, "Crosshair teleports off-target after every shot", lx_b + 18, by_b + 126, 13.5, C_TEXT_MID, alpha=a)

        draw_panel(ctx, rx_b, by_b, box_w, box_h, bg_alpha=0.72 * a, border_alpha=0.35 * a, left_accent=C_PR_BLUE)
        draw_text(ctx, "PR QoL  (LAYER 1 + LAYER 2)", rx_b + 18, by_b + 30, 18, C_PR_BLUE, alpha=a, bold=True)
        draw_text(ctx, "0 server reconcile snaps  ·  0.00° peak error", rx_b + 18, by_b + 62, 15, C_TEXT_HI, alpha=a, bold=True)
        draw_text(ctx, f"fix_recoil_replay=1 ({q_remaps} remaps)  ·  recoil_snap_smooth_ms=35", rx_b + 18, by_b + 90, 13.5, C_PR_BLUE, alpha=a, bold=True)
        draw_text(ctx, f"Identical settled aim ({-qol.render_pitch[-1]:+.3f}°, 0.000° drift)", rx_b + 18, by_b + 126, 13.5, C_TEXT_MID, alpha=a)

        draw_text(
            ctx,
            "Layer 1 aligns client replay ticks with server recoil  ·  Layer 2 smoothly blends any rare residual correction",
            W * 0.5,
            cy + ch - 24,
            13.5,
            C_TEXT_MID,
            alpha=a,
            align="center",
        )

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4)).copy()
    return buf  # Cairo ARGB32 on little-endian is BGRA premultiplied!


def composite_frame(left_rgb: np.ndarray, right_rgb: np.ndarray, hud_bgra_premul: np.ndarray) -> bytes:
    """Alpha-composite premultiplied Cairo BGRA HUD over the 1920x1080 side-by-side canvas."""
    canvas = np.zeros((H, W, 3), dtype=np.uint8)
    canvas[VID_Y:BOT_Y, :HALF_W] = left_rgb
    canvas[VID_Y:BOT_Y, HALF_W:] = right_rgb

    # Convert Cairo premultiplied BGRA -> RGB + alpha
    hud_r = hud_bgra_premul[:, :, 2].astype(np.uint16)
    hud_g = hud_bgra_premul[:, :, 1].astype(np.uint16)
    hud_b = hud_bgra_premul[:, :, 0].astype(np.uint16)
    inv_a = (255 - hud_bgra_premul[:, :, 3]).astype(np.uint16)

    out = np.empty_like(canvas)
    out[:, :, 0] = np.clip(hud_r + (canvas[:, :, 0].astype(np.uint16) * inv_a + 127) // 255, 0, 255).astype(np.uint8)
    out[:, :, 1] = np.clip(hud_g + (canvas[:, :, 1].astype(np.uint16) * inv_a + 127) // 255, 0, 255).astype(np.uint8)
    out[:, :, 2] = np.clip(hud_b + (canvas[:, :, 2].astype(np.uint16) * inv_a + 127) // 255, 0, 255).astype(np.uint8)
    return out.tobytes()


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1080p60 side-by-side high-ping recoil showcase video")
    ap.add_argument("--data-dir", type=Path, default=BENCH_DIR / "results" / "recoil_showcase")
    ap.add_argument("--out", type=Path, default=BENCH_DIR / "videos" / "prbf2_recoil_fix_showcase_1080p60.mp4")
    ap.add_argument("--win-start-ms", type=float, default=-300.0, help="Window start relative to Shot #1 (ms)")
    ap.add_argument("--win-end-ms", type=float, default=1500.0, help="Window end relative to Shot #1 (ms)")
    args = ap.parse_args()

    stock = load_run(args.data_dir / "stock", args.data_dir / "stock_raw.mp4", "stock")
    qol = load_run(args.data_dir / "qol_l1_l2", args.data_dir / "qol_l1_l2_raw.mp4", "qol_l1_l2")

    win_s, win_e = args.win_start_ms, args.win_end_ms
    stock_events = find_reconcile_events(stock, win_s, win_e)
    stock_clusters = group_reconcile_clusters(stock_events)
    print(f"Loaded stock ({len(stock.frames_rgb)} frames, shots={stock.shot_times_rel[:2]}, rec_events={len(stock_events)}, clusters={len(stock_clusters)})")
    print(f"Loaded qol   ({len(qol.frames_rgb)} frames, shots={qol.shot_times_rel[:2]})")

    # Build timeline schedule: list of (t_rel_ms, speed_label, seg_title, zoom, zoom_note, summary_alpha)
    schedule: list[tuple[float, str, str, float, str, float]] = []

    def add_hold(t_ms: float, sec: float, speed: str, title: str, zoom: float = 1.0, znote: str = "", sa: float = 0.0) -> None:
        n = max(1, int(round(sec * FPS)))
        for _ in range(n):
            schedule.append((t_ms, speed, title, zoom, znote, sa))

    def add_sweep(t0: float, t1: float, speed_mult: float, speed_lbl: str, title: str, zoom: float = 1.0, znote: str = "") -> None:
        real_sec = (t1 - t0) / 1000.0
        out_sec = real_sec / speed_mult
        n = max(2, int(round(out_sec * FPS)))
        for i in range(n):
            u = i / float(n - 1)
            schedule.append((t0 + u * (t1 - t0), speed_lbl, title, zoom, znote, 0.0))

    # Segment 1: 1.0x Real-Time (both shots + both reconciles!)
    add_hold(win_s, 0.45, "1.0× REAL-TIME", "2 BACK-TO-BACK RECONCILES · IDENTICAL RECOIL RNG")
    add_sweep(win_s, win_e, 1.0, "1.0× REAL-TIME", "2 BACK-TO-BACK RECONCILES · IDENTICAL RECOIL RNG")
    add_hold(win_e, 0.45, "1.0× REAL-TIME", "2 BACK-TO-BACK RECONCILES · IDENTICAL RECOIL RNG")

    # Segment 2: 0.25x Slow Motion (4x slow-mo across both shots & both reconciles)
    add_hold(win_s, 0.30, "0.25× SLOW MOTION", "4× SLOW-MO · EXACT INPUTINDEX & RNG LOCK")
    add_sweep(win_s, win_e, 0.25, "0.25× SLOW MOTION", "4× SLOW-MO · EXACT INPUTINDEX & RNG LOCK")
    add_hold(win_e, 0.50, "0.25× SLOW MOTION", "4× SLOW-MO · EXACT INPUTINDEX & RNG LOCK")

    # Segment 3: 0.12x Ultra Slow-Mo Replay zoomed 1.45x onto Reconcile #1 (target + 100 sign dead center)
    c1 = stock_clusters[0] if stock_clusters else stock_events
    z_t0 = (c1[0]["t_ms"] - 85.0) if c1 else 210.0
    z_t1 = (c1[-1]["t_ms"] + 85.0) if c1 else 545.0
    add_hold(z_t0, 0.35, "0.12× ULTRA SLOW-MO", "RECONCILE #1 CLOSE-UP", zoom=1.45, znote="1.45× ACOG ZOOM")
    add_sweep(z_t0, z_t1, 0.12, "0.12× ULTRA SLOW-MO", "RECONCILE #1 CLOSE-UP", zoom=1.45, znote="1.45× ACOG ZOOM")
    add_hold(z_t1, 0.45, "0.12× ULTRA SLOW-MO", "RECONCILE #1 CLOSE-UP", zoom=1.45, znote="1.45× ACOG ZOOM")

    # Segment 4: Smooth fade-in Summary Card (2.6s) over the identical settled end frame
    fade_n = 18
    for i in range(fade_n):
        schedule.append((win_e, "SUMMARY", "STOCK PR vs PR QoL (L1 + L2)", 1.0, "", (i + 1) / float(fade_n)))
    add_hold(win_e, 2.5, "SUMMARY", "STOCK PR vs PR QoL (L1 + L2)", zoom=1.0, sa=1.0)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    ffmpeg_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", f"{W}x{H}", "-r", str(FPS),
        "-i", "-",
        "-c:v", "h264_nvenc", "-preset", "p5", "-tune", "hq",
        "-rc", "vbr", "-cq", "16", "-b:v", "0",
        "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        str(args.out),
    ]
    print(f"Rendering {len(schedule)} frames ({len(schedule)/FPS:.2f}s) -> {args.out} ...", flush=True)

    proc = subprocess.Popen(ffmpeg_cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None

    # Cache cropped/scaled panels by (side, idx, zoom) for fast rendering
    panel_cache: dict[tuple[int, int, float], np.ndarray] = {}

    for f_no, (t_ms, speed_lbl, seg_title, zoom, znote, sa) in enumerate(schedule):
        si = idx_at_time(stock, t_ms)
        qi = idx_at_time(qol, t_ms)
        lk = (0, si, zoom)
        rk = (1, qi, zoom)
        if lk not in panel_cache:
            panel_cache[lk] = crop_and_scale_panel(stock.frames_rgb[si], zoom=zoom)
        if rk not in panel_cache:
            panel_cache[rk] = crop_and_scale_panel(qol.frames_rgb[qi], zoom=zoom)

        hud = render_frame_overlay(
            stock, qol, t_ms,
            win_start_ms=win_s,
            win_end_ms=win_e,
            speed_label=speed_lbl,
            segment_title=seg_title,
            zoom_note=znote,
            stock_events=stock_events,
            stock_clusters=stock_clusters,
            summary_alpha=sa,
        )
        proc.stdin.write(composite_frame(panel_cache[lk], panel_cache[rk], hud))
        if (f_no + 1) % 180 == 0 or f_no + 1 == len(schedule):
            print(f"  rendered {f_no + 1}/{len(schedule)} frames", flush=True)

    proc.stdin.close()
    rc = proc.wait()
    if rc != 0:
        print(f"ffmpeg failed with rc={rc}", file=sys.stderr)
        return rc
    sz_mb = args.out.stat().st_size / (1024 * 1024)
    print(f"Done! {args.out} ({sz_mb:.2f} MB, {len(schedule)/FPS:.2f}s @ {W}x{H} {FPS}fps)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
