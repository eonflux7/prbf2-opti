#!/usr/bin/env python3
"""1080p60 side-by-side slow-motion showcase compositor for PR:BF2 infantry interp/extrap accuracy.

Reads matched 120 FPS captures + 1:1 frame-synced infantry_trace.csv from
bench/results/infantry_showcase/{left,right} and renders a crisp 1080p60
comparison video with:
  - Left half: Stock PR (4x ACOG crop with baked Cyan Client vs Red Server LagComp 3D hitboxes)
  - Right half: PR QoL (Mode 1 zero-added-delay or Mode 2 adaptive pure-interpolation)
  - Bottom panel: Synchronized real-time error chart (cm) + AimHitReg & mode telemetry
  - Segment 1: 1.0x Real-Time full run
  - Segment 2: 0.5x Slow Motion highlight over peak movement window

Usage:
  python3 bench/render_infantry_showcase.py --left v2_field_stock_70 --right v2_field_m1_70 \
      --title "FIELD SPRINT  |  70ms NORMAL PING" \
      --out bench/results/infantry_showcase/compare_field_70ms.mp4
"""

from __future__ import annotations

import argparse
import csv
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

import cairo
import numpy as np
from PIL import Image

BENCH_DIR = Path(__file__).resolve().parent
DEFAULT_IN_ROOT = BENCH_DIR / "results" / "infantry_showcase"

W, H = 1920, 1080
HALF_W = W // 2  # 960
FPS = 60

TOP_BAR_H = 68
VID_Y = TOP_BAR_H
VID_H = 666
BOT_Y = VID_Y + VID_H  # 734
BOT_H = H - BOT_Y      # 346

SRC_W, SRC_H = 1280, 720
# Center-focused crop framing the 4x ACOG cleanly (768x532 -> 960x666 aspect-matched)
CROP_X0, CROP_X1 = 256, 1024
CROP_Y0, CROP_Y1 = 56, 588

C_BG = (0.043, 0.055, 0.075)
C_PANEL = (0.058, 0.074, 0.102)
C_LINE = (0.380, 0.480, 0.600)
C_BLUE = (0.255, 0.643, 0.980)
C_RED = (0.925, 0.365, 0.335)
C_CYAN = (0.160, 0.950, 0.860)
C_YELLOW = (0.960, 0.830, 0.240)
C_GREEN = (0.350, 0.950, 0.520)
C_TEXT_HI = (0.955, 0.968, 0.990)
C_TEXT_MID = (0.765, 0.820, 0.885)
C_TEXT_LO = (0.560, 0.635, 0.720)


@dataclass
class InfantryRun:
    name: str
    display_label: str
    frames: list[np.ndarray]
    time_s: np.ndarray
    head_err_cm: np.ndarray
    root_err_cm: np.ndarray
    lat_err_cm: np.ndarray
    pred_state: np.ndarray
    speed_ms: np.ndarray
    hit_agree: np.ndarray
    srv_interp_ms: np.ndarray


def decode_frames(mp4_path: Path) -> list[np.ndarray]:
    raw = subprocess.check_output([
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", str(mp4_path),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
    ])
    fb = SRC_W * SRC_H * 3
    n = len(raw) // fb
    return [
        np.frombuffer(raw, dtype=np.uint8, count=fb, offset=i * fb).reshape((SRC_H, SRC_W, 3))
        for i in range(n)
    ]


def load_run(root: Path, name: str, display_label: str) -> InfantryRun:
    run_dir = root / name
    mp4 = root / f"{name}.mp4"
    csv_path = run_dir / "infantry_trace.csv"
    if not csv_path.exists():
        raise FileNotFoundError(f"Missing trace CSV: {csv_path}")
    if not mp4.exists():
        raise FileNotFoundError(f"Missing capture MP4: {mp4}")

    rows = list(csv.DictReader(csv_path.open("r", encoding="utf-8", newline="")))
    frames = decode_frames(mp4)
    n = min(len(rows), len(frames))
    rows = rows[:n]
    frames = frames[:n]

    return InfantryRun(
        name=name,
        display_label=display_label,
        frames=frames,
        time_s=np.array([float(r["time_ms"]) * 0.001 for r in rows], dtype=np.float64),
        head_err_cm=np.array([float(r["err_head_cm"]) for r in rows], dtype=np.float64),
        root_err_cm=np.array([float(r["err_root_cm"]) for r in rows], dtype=np.float64),
        lat_err_cm=np.array([float(r["err_lateral_cm"]) for r in rows], dtype=np.float64),
        pred_state=np.array([int(r["pred_state"]) for r in rows], dtype=np.int32),
        speed_ms=np.array([float(r["target_speed_ms"]) for r in rows], dtype=np.float64),
        hit_agree=np.array([1 if r["client_hit"] == r["server_hit"] else 0 for r in rows], dtype=np.int32),
        srv_interp_ms=np.array([float(r["srv_interp_ms"]) for r in rows], dtype=np.float64),
    )


def crop_resize(frame: np.ndarray) -> np.ndarray:
    cropped = frame[CROP_Y0:CROP_Y1, CROP_X0:CROP_X1]
    return np.asarray(Image.fromarray(cropped).resize((HALF_W, VID_H), Image.Resampling.BILINEAR), dtype=np.uint8)


def mode_label(st: int) -> str:
    return {2: "INTERP", 1: "EXTRAP", 0: "SNAP"}.get(int(st), "N/A")


def draw_frame(
    canvas_rgb: np.ndarray,
    left: InfantryRun,
    right: InfantryRun,
    idx_l: int,
    idx_r: int,
    title: str,
    speed_badge: str,
    y_max_cm: float,
) -> np.ndarray:
    # Fill background and blit cropped video halves
    canvas_rgb[:, :, :] = (11, 14, 19)
    canvas_rgb[VID_Y:VID_Y + VID_H, 0:HALF_W] = crop_resize(left.frames[idx_l])
    canvas_rgb[VID_Y:VID_Y + VID_H, HALF_W:W] = crop_resize(right.frames[idx_r])

    # Render crisp vector HUD overlay via Cairo ARGB32 then alpha-composite
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.select_font_face("DejaVu Sans Mono", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)

    # Top bar background
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, TOP_BAR_H)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.55)
    ctx.set_line_width(1.5)
    ctx.move_to(0, TOP_BAR_H - 0.5)
    ctx.line_to(W, TOP_BAR_H - 0.5)
    ctx.stroke()

    # Title + speed badge + legend
    ctx.set_font_size(22)
    ctx.set_source_rgba(*C_TEXT_HI, 1.0)
    ctx.move_to(24, 30)
    ctx.show_text(title)

    ctx.set_font_size(14)
    ctx.set_source_rgba(*C_CYAN, 1.0)
    ctx.rectangle(24, 42, 12, 12)
    ctx.fill()
    ctx.move_to(42, 53)
    ctx.show_text("Client Hitbox (What You Aim At)")

    ctx.set_source_rgba(*C_RED, 1.0)
    ctx.rectangle(340, 42, 12, 12)
    ctx.fill()
    ctx.move_to(358, 53)
    ctx.show_text("Server LagComp Hitbox (Where Shot Registers)")

    ctx.set_source_rgba(*C_YELLOW, 0.9)
    ctx.rectangle(775, 42, 12, 12)
    ctx.fill()
    ctx.move_to(793, 53)
    ctx.show_text("Server Live")

    # Speed badge (top right)
    ctx.set_source_rgba(*C_YELLOW, 0.18)
    ctx.rectangle(W - 250, 14, 226, 38)
    ctx.fill()
    ctx.set_source_rgba(*C_YELLOW, 0.85)
    ctx.set_line_width(1.5)
    ctx.rectangle(W - 250, 14, 226, 38)
    ctx.stroke()
    ctx.set_font_size(17)
    ctx.move_to(W - 234, 39)
    ctx.show_text(speed_badge)

    # Center split hairline
    ctx.set_source_rgba(*C_LINE, 0.85)
    ctx.set_line_width(2.0)
    ctx.move_to(HALF_W, VID_Y)
    ctx.line_to(HALF_W, VID_Y + VID_H)
    ctx.stroke()

    # Side badges over top-left of each half (cleanly masks cropped in-game HUD remnant)
    for x0, run, idx, accent in (
        (0, left, idx_l, C_RED),
        (HALF_W, right, idx_r, C_BLUE),
    ):
        ctx.set_source_rgba(*C_BG, 0.96)
        ctx.rectangle(x0, VID_Y, 416, 140)
        ctx.fill()
        ctx.set_source_rgba(*accent, 0.95)
        ctx.rectangle(x0, VID_Y, 5, 140)
        ctx.fill()
        ctx.set_source_rgba(*C_LINE, 0.35)
        ctx.set_line_width(1.0)
        ctx.rectangle(x0 + 0.5, VID_Y + 0.5, 415, 139)
        ctx.stroke()

        ctx.set_font_size(18)
        ctx.set_source_rgba(*accent, 1.0)
        ctx.move_to(x0 + 18, VID_Y + 30)
        ctx.show_text(run.display_label)

        ctx.set_font_size(15)
        ctx.set_source_rgba(*C_TEXT_HI, 1.0)
        ctx.move_to(x0 + 18, VID_Y + 58)
        ctx.show_text(
            f"Root Err: {run.root_err_cm[idx]:4.1f} cm   Head: {run.head_err_cm[idx]:4.1f} cm"
        )
        ctx.set_font_size(14)
        ctx.set_source_rgba(*C_TEXT_MID, 1.0)
        ctx.move_to(x0 + 18, VID_Y + 84)
        ctx.show_text(
            f"Mode: {mode_label(run.pred_state[idx]):6s}   Srv Interp: {run.srv_interp_ms[idx]:3.0f} ms"
        )
        hit_ok = bool(run.hit_agree[idx])
        ctx.set_source_rgba(*(C_GREEN if hit_ok else C_RED), 1.0)
        ctx.move_to(x0 + 18, VID_Y + 112)
        ctx.show_text(
            f"Virtual Chest Shot: {'REGISTERED (HIT)' if hit_ok else 'DESYNCED (MISS!)'}"
        )

    # Bottom panel background + top divider
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, BOT_Y, W, BOT_H)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.55)
    ctx.set_line_width(1.5)
    ctx.move_to(0, BOT_Y + 0.5)
    ctx.line_to(W, BOT_Y + 0.5)
    ctx.stroke()

    # Graph box
    gx, gy, gw, gh = 78, BOT_Y + 34, 1340, BOT_H - 64
    ctx.set_source_rgba(*C_PANEL, 1.0)
    ctx.rectangle(gx, gy, gw, gh)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.45)
    ctx.set_line_width(1.0)
    ctx.rectangle(gx, gy, gw, gh)
    ctx.stroke()

    # Grid lines & Y-axis labels
    ctx.set_font_size(12)
    for cm in (0, 10, 20, 30, 40):
        if cm > y_max_cm:
            continue
        yy = gy + gh - (cm / y_max_cm) * gh
        ctx.set_source_rgba(*C_LINE, 0.25)
        ctx.move_to(gx, yy)
        ctx.line_to(gx + gw, yy)
        ctx.stroke()
        ctx.set_source_rgba(*C_TEXT_LO, 1.0)
        ctx.move_to(24, yy + 4)
        ctx.show_text(f"{cm:2d}cm")

    ctx.set_font_size(13)
    ctx.set_source_rgba(*C_TEXT_MID, 1.0)
    ctx.move_to(gx, BOT_Y + 22)
    ctx.show_text("CLIENT vs SERVER LAG-COMP POSITION ERROR (ROOT cm)  —  LOWER IS MORE ACCURATE")

    t_max = max(float(left.time_s[-1]), float(right.time_s[-1]), 1.0)

    def plot_curve(run: InfantryRun, color: tuple[float, float, float], width: float) -> None:
        ctx.set_source_rgba(*color, 0.95)
        ctx.set_line_width(width)
        for i in range(len(run.time_s)):
            px = gx + (run.time_s[i] / t_max) * gw
            py = gy + gh - (min(run.root_err_cm[i], y_max_cm) / y_max_cm) * gh
            if i == 0:
                ctx.move_to(px, py)
            else:
                ctx.line_to(px, py)
        ctx.stroke()

    plot_curve(left, C_RED, 2.2)
    plot_curve(right, C_BLUE, 2.6)

    # Playhead
    t_now = float(left.time_s[idx_l])
    px_now = gx + (t_now / t_max) * gw
    ctx.set_source_rgba(*C_TEXT_HI, 0.9)
    ctx.set_line_width(1.8)
    ctx.move_to(px_now, gy)
    ctx.line_to(px_now, gy + gh)
    ctx.stroke()

    # Right-side summary metrics panel
    sx = gx + gw + 28
    sy = gy
    sw = W - sx - 24
    ctx.set_source_rgba(*C_PANEL, 1.0)
    ctx.rectangle(sx, sy, sw, gh)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.45)
    ctx.rectangle(sx, sy, sw, gh)
    ctx.stroke()

    def draw_stats_block(y_top: float, run: InfantryRun, color: tuple[float, float, float]) -> None:
        mean_h = float(np.mean(run.head_err_cm))
        p95_h = float(np.percentile(run.head_err_cm, 95))
        max_h = float(np.max(run.head_err_cm))
        mean_r = float(np.mean(run.root_err_cm))
        hit_pct = 100.0 * float(np.mean(run.hit_agree))
        misses = int(np.sum(run.hit_agree == 0))
        ctx.set_font_size(15)
        ctx.set_source_rgba(*color, 1.0)
        ctx.move_to(sx + 16, y_top)
        ctx.show_text(run.display_label)
        ctx.set_font_size(13)
        ctx.set_source_rgba(*C_TEXT_HI, 1.0)
        ctx.move_to(sx + 16, y_top + 24)
        ctx.show_text(f"Head Mean/p95/Max: {mean_h:4.1f} / {p95_h:4.1f} / {max_h:4.1f} cm")
        ctx.move_to(sx + 16, y_top + 44)
        ctx.show_text(f"Root Mean:         {mean_r:4.1f} cm")
        ctx.move_to(sx + 16, y_top + 64)
        ctx.show_text(f"AimHitReg:         {hit_pct:5.1f}% ({misses} misses)")

    draw_stats_block(sy + 30, left, C_RED)
    ctx.set_source_rgba(*C_LINE, 0.35)
    ctx.move_to(sx + 16, sy + gh * 0.5)
    ctx.line_to(sx + sw - 16, sy + gh * 0.5)
    ctx.stroke()
    draw_stats_block(sy + gh * 0.5 + 30, right, C_BLUE)

    # Composite Cairo BGRA (premultiplied) onto canvas_rgb
    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    alpha = buf[:, :, 3:4].astype(np.float32) / 255.0
    ov_rgb = buf[:, :, 2::-1].astype(np.float32)
    out = np.clip(ov_rgb + canvas_rgb.astype(np.float32) * (1.0 - alpha), 0, 255).astype(np.uint8)
    return out


def render_worst_still(
    left: InfantryRun,
    right: InfantryRun,
    idx_l: int,
    idx_r: int,
    title: str,
    callout: str,
    y_max_cm: float,
    out_png: Path,
    zoom_box: tuple[int, int, int, int] | None = None,
) -> np.ndarray:
    """Render a crisp 1920x1080 worst-moment comparison still with magnified target loupes."""
    canvas = np.zeros((H, W, 3), dtype=np.uint8)
    img = draw_frame(canvas, left, right, idx_l, idx_r, title, "WORST MOMENT", y_max_cm)

    # Magnified target loupe (2.6x zoom on the soldier inside the scope) placed bottom-right of each half
    if zoom_box is not None:
        zx0, zy0, zx1, zy1 = zoom_box
        loupe_w, loupe_h = 264, 210
        for side_idx, (src_frame, x_base, accent) in enumerate((
            (left.frames[idx_l], 0, C_RED),
            (right.frames[idx_r], HALF_W, C_BLUE),
        )):
            # Clamp zoom box inside source 1280x720
            x0 = max(0, min(SRC_W - 20, zx0))
            y0 = max(0, min(SRC_H - 20, zy0))
            x1 = max(x0 + 20, min(SRC_W, zx1))
            y1 = max(y0 + 20, min(SRC_H, zy1))
            patch = src_frame[y0:y1, x0:x1]
            zoomed = np.asarray(
                Image.fromarray(patch).resize((loupe_w, loupe_h), Image.Resampling.NEAREST),
                dtype=np.uint8,
            )
            lx = x_base + HALF_W - loupe_w - 16
            ly = VID_Y + VID_H - loupe_h - 52
            img[ly:ly + loupe_h, lx:lx + loupe_w] = zoomed

            # Draw crisp Cairo border + "2.6x TARGET ZOOM" label + callout banner
            surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
            ctx = cairo.Context(surf)
            ctx.select_font_face("DejaVu Sans Mono", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
            ctx.set_source_rgba(*accent, 0.95)
            ctx.set_line_width(2.5)
            ctx.rectangle(lx, ly, loupe_w, loupe_h)
            ctx.stroke()
            ctx.set_source_rgba(*C_BG, 0.88)
            ctx.rectangle(lx, ly - 24, loupe_w, 24)
            ctx.fill()
            ctx.set_font_size(13)
            ctx.set_source_rgba(*accent, 1.0)
            ctx.move_to(lx + 10, ly - 7)
            ctx.show_text("TARGET ZOOM (CYAN vs RED)")
            if side_idx == 1 and callout:
                # Bottom callout pill centered above the bottom panel divider
                tw = min(1100, len(callout) * 10 + 40)
                bx = (W - tw) // 2
                by = VID_Y + VID_H - 42
                ctx.set_source_rgba(*C_BG, 0.92)
                ctx.rectangle(bx, by, tw, 34)
                ctx.fill()
                ctx.set_source_rgba(*C_YELLOW, 0.9)
                ctx.set_line_width(1.5)
                ctx.rectangle(bx, by, tw, 34)
                ctx.stroke()
                ctx.set_font_size(15)
                ctx.set_source_rgba(*C_YELLOW, 1.0)
                ctx.move_to(bx + 18, by + 22)
                ctx.show_text(callout)
            buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
            alpha = buf[:, :, 3:4].astype(np.float32) / 255.0
            ov_rgb = buf[:, :, 2::-1].astype(np.float32)
            img = np.clip(ov_rgb + img.astype(np.float32) * (1.0 - alpha), 0, 255).astype(np.uint8)

    out_png.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(img).save(out_png)
    print(f"Saved still: {out_png}")
    return img


def draw_title_card(heading: str, subtitle: str, bullets: list[str]) -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    # Subtle outer frame
    ctx.set_source_rgba(*C_LINE, 0.35)
    ctx.set_line_width(2.0)
    ctx.rectangle(48, 48, W - 96, H - 96)
    ctx.stroke()

    ctx.set_source_rgba(*C_BLUE, 1.0)
    ctx.rectangle(96, 175, 10, 110)
    ctx.fill()

    ctx.select_font_face("DejaVu Sans Mono", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
    ctx.set_font_size(48)
    ctx.set_source_rgba(*C_TEXT_HI, 1.0)
    ctx.move_to(128, 224)
    ctx.show_text(heading)

    ctx.set_font_size(24)
    ctx.set_source_rgba(*C_BLUE, 1.0)
    ctx.move_to(128, 272)
    ctx.show_text(subtitle)

    y = 365
    ctx.set_font_size(22)
    for b in bullets:
        ctx.set_source_rgba(*C_YELLOW, 1.0)
        ctx.move_to(128, y)
        ctx.show_text(">")
        ctx.set_source_rgba(*C_TEXT_MID, 1.0)
        ctx.move_to(160, y)
        ctx.show_text(b)
        y += 50

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def draw_summary_card(rows: list[tuple[str, str, str, str, str]]) -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    ctx.select_font_face("DejaVu Sans Mono", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
    ctx.set_font_size(38)
    ctx.set_source_rgba(*C_TEXT_HI, 1.0)
    ctx.move_to(90, 115)
    ctx.show_text("A QUEST ON IMPROVING INFANTRY INTERP — SUMMARY")

    ctx.set_font_size(20)
    ctx.set_source_rgba(*C_BLUE, 1.0)
    ctx.move_to(90, 155)
    ctx.show_text("Retail PRBF2.exe + PRBF2_w32ded.exe  |  Authoritative Server LagComp Hitbox Verification")

    # Table header
    tx, ty = 90, 220
    ctx.set_source_rgba(*C_PANEL, 1.0)
    ctx.rectangle(tx, ty, W - 180, 52)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.5)
    ctx.set_line_width(1.5)
    ctx.rectangle(tx, ty, W - 180, 52)
    ctx.stroke()

    cols = [tx + 20, tx + 390, tx + 760, tx + 1140, tx + 1480]
    headers = ["SCENARIO / NETWORK", "STOCK PR:BF2", "PR QoL UPGRADED", "ROOT ERR DELTA", "AIM HIT-REG"]
    ctx.set_font_size(18)
    ctx.set_source_rgba(*C_YELLOW, 1.0)
    for cx, h in zip(cols, headers):
        ctx.move_to(cx, ty + 33)
        ctx.show_text(h)

    ry = ty + 62
    for idx, (scen, stk, qol, delta, hit) in enumerate(rows):
        if idx % 2 == 0:
            ctx.set_source_rgba(*C_PANEL, 0.55)
            ctx.rectangle(tx, ry, W - 180, 74)
            ctx.fill()
        ctx.set_font_size(19)
        ctx.set_source_rgba(*C_TEXT_HI, 1.0)
        ctx.move_to(cols[0], ry + 45)
        ctx.show_text(scen)
        ctx.set_source_rgba(*C_RED, 1.0)
        ctx.move_to(cols[1], ry + 45)
        ctx.show_text(stk)
        ctx.set_source_rgba(*C_BLUE, 1.0)
        ctx.move_to(cols[2], ry + 45)
        ctx.show_text(qol)
        ctx.set_source_rgba(*C_GREEN, 1.0)
        ctx.move_to(cols[3], ry + 45)
        ctx.show_text(delta)
        ctx.set_source_rgba(*C_GREEN, 1.0)
        ctx.move_to(cols[4], ry + 45)
        ctx.show_text(hit)
        ry += 80

    # Footer note
    ctx.set_font_size(18)
    ctx.set_source_rgba(*C_TEXT_MID, 1.0)
    ctx.move_to(90, H - 110)
    ctx.show_text("Mode 1 (default): 0 ms added peek delay  |  32-slot Hermite + damped extrap + 20 ms rewind parity")
    ctx.move_to(90, H - 76)
    ctx.show_text("Mode 2 (opt-in):  Adaptive matched interp window (honestly synced with PR LatencyCompensation)")

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def build_combined_showcase(in_root: Path, out_dir: Path) -> int:
    """Build combined 1080p60 showcase MP4 + 4 worst-moment PNG stills + 2x2 contact sheet."""
    out_dir.mkdir(parents=True, exist_ok=True)

    # Load all 4 matched pairs
    p_f70 = (
        load_run(in_root, "v2_field_stock_70", "STOCK PR:BF2 (70ms)"),
        load_run(in_root, "v2_field_m1_70", "PR QoL MODE 1 (ZERO DELAY)"),
    )
    p_c70 = (
        load_run(in_root, "v2_corner_stock_70", "STOCK PR:BF2 (70ms)"),
        load_run(in_root, "v2_corner_m1_70", "PR QoL MODE 1 (ZERO DELAY)"),
    )
    p_f160 = (
        load_run(in_root, "v2_field_stock_160", "STOCK PR:BF2 (160ms ±45ms)"),
        load_run(in_root, "v2_field_m2_160", "PR QoL MODE 2 (ADAPTIVE INTERP)"),
    )
    p_f200 = (
        load_run(in_root, "v3_field_stock_loss200", "STOCK PR:BF2 (200ms + LOSS)"),
        load_run(in_root, "v3_field_m2_loss200", "PR QoL MODE 2 (ADAPTIVE INTERP)"),
    )

    # 1. Generate 4 worst-moment comparison stills with 2.6x target zoom loupes
    stills: list[np.ndarray] = []
    still_specs = [
        (
            p_f70, 250, 253,
            "WORST MOMENT #1  |  FIELD SPRINT @ NORMAL 70ms PING (±4ms, 0% LOSS)",
            "STOCK: 20.3cm BEHIND (CHEST SHOT MISS)  ->  PR QoL MODE 1: 2.5cm LOCKED (HIT, 0ms ADDED DELAY)",
            35.0, out_dir / "still_01_field_70ms_worst.png", (505, 330, 645, 442),
        ),
        (
            p_c70, 348, 352,
            "WORST MOMENT #2  |  CORNER PEEK @ NORMAL 70ms PING (±4ms, 0% LOSS)",
            "STOCK: 9.3cm CORNER LAG  ->  PR QoL MODE 1: 1.7cm (5.5x TIGHTER AT BARRACKS EDGE)",
            25.0, out_dir / "still_02_corner_70ms_worst.png", (550, 335, 690, 447),
        ),
        (
            p_f160, 561, 564,
            "WORST MOMENT #3  |  FIELD SPRINT @ 160ms HIGH JITTER (±45ms)",
            "STOCK: 55.3cm BACKWARD SNAP (MISS!)  ->  PR QoL MODE 2: 8.1cm PURE INTERP (HIT!)",
            60.0, out_dir / "still_03_field_160ms_snap.png", (500, 330, 640, 442),
        ),
        (
            p_f200, 334, 328,
            "WORST MOMENT #4  |  ABRUPT STOP @ 200ms PING + PACKET LOSS",
            "STOCK: 27.4cm EXTRAP OVERSHOOT  ->  PR QoL MODE 2: 0.8cm PURE INTERP (34x TIGHTER!)",
            40.0, out_dir / "still_04_field_200ms_loss_stop.png", (415, 330, 555, 442),
        ),
    ]
    for (l_run, r_run), fl, fr, title, callout, ymax, png_path, zbox in still_specs:
        stills.append(render_worst_still(l_run, r_run, fl, fr, title, callout, ymax, png_path, zbox))

    # Build 2x2 master comparison contact sheet (1920x1080)
    sheet = np.zeros((H, W, 3), dtype=np.uint8)
    for k, s_img in enumerate(stills):
        thumb = np.asarray(Image.fromarray(s_img).resize((HALF_W, H // 2), Image.Resampling.LANCZOS), dtype=np.uint8)
        r = k // 2
        c = k % 2
        sheet[r * (H // 2):(r + 1) * (H // 2), c * HALF_W:(c + 1) * HALF_W] = thumb
    # Thin cross dividers
    sheet[H // 2 - 2:H // 2 + 2, :, :] = (110, 145, 185)
    sheet[:, HALF_W - 2:HALF_W + 2, :] = (110, 145, 185)
    sheet_path = out_dir / "stills_combined_sheet.png"
    Image.fromarray(sheet).save(sheet_path)
    print(f"Saved 2x2 contact sheet: {sheet_path}")

    # 2. Build unified 1080p60 combined showcase video (~36s)
    out_mp4 = out_dir / "prbf2_infantry_interp_showcase_1080p60.mp4"
    ffmpeg_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(FPS),
        "-i", "-",
        "-c:v", "libx264", "-preset", "medium", "-crf", "19", "-pix_fmt", "yuv420p",
        "-movflags", "+faststart",
        str(out_mp4),
    ]
    proc = subprocess.Popen(ffmpeg_cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None
    canvas = np.zeros((H, W, 3), dtype=np.uint8)

    def write_hold(frame_rgb: np.ndarray, seconds: float) -> None:
        raw = frame_rgb.tobytes()
        for _ in range(int(round(seconds * FPS))):
            proc.stdin.write(raw)

    def write_segment(
        l_run: InfantryRun, r_run: InfantryRun, f_start: int, f_end: int,
        step: int, repeat: int, title: str, badge: str, y_max: float,
    ) -> None:
        n_lim = min(len(l_run.frames), f_end)
        for i in range(f_start, n_lim, step):
            idx_r = int(np.argmin(np.abs(r_run.time_s - l_run.time_s[i])))
            img = draw_frame(canvas, l_run, r_run, i, idx_r, title, badge, y_max)
            raw = img.tobytes()
            for _ in range(repeat):
                proc.stdin.write(raw)

    # Opening Title Card (2.0s)
    intro = draw_title_card(
        "A QUEST ON IMPROVING INFANTRY INTERP",
        "Project Reality: BF2  |  Client vs Authoritative Server Lag-Comp Hitbox",
        [
            "Deterministic 3-process test harness: PRBF2_w32ded + 4x ACOG Observer + Scripted Actor",
            "Live 3D hitboxes: CYAN = Client (what you aim at)  vs  RED = Server LagComp (shot hitreg)",
            "Tested across Normal 70ms ping, 160ms High Jitter (±45ms), and 200ms + Packet Loss",
            "100% client-side PR QoL upgrade: Mode 1 (0ms added delay) & Mode 2 (adaptive pure-interp)",
        ],
    )
    write_hold(intro, 2.2)

    # Chapter 1: Field Sprint @ Normal 70ms (Stock vs Mode 1)
    t1 = "1/4  FIELD SPRINT  |  NORMAL 70ms PING (±4ms, 0% LOSS)  —  MODE 1 (0ms DELAY)"
    write_segment(p_f70[0], p_f70[1], 60, 340, step=2, repeat=1, title=t1, badge="1.0x REAL-TIME", y_max=35.0)
    write_segment(p_f70[0], p_f70[1], 220, 280, step=1, repeat=2, title=t1, badge="0.25x SLOW-MO", y_max=35.0)
    write_hold(stills[0], 2.0)

    # Chapter 2: Corner Creep @ Normal 70ms (Stock vs Mode 1)
    t2 = "2/4  CORNER PEEK  |  NORMAL 70ms PING (±4ms, 0% LOSS)  —  MODE 1 (0ms DELAY)"
    write_segment(p_c70[0], p_c70[1], 260, 620, step=2, repeat=1, title=t2, badge="1.0x REAL-TIME", y_max=25.0)
    write_hold(stills[1], 2.0)

    # Chapter 3: Field Sprint @ 160ms High Jitter (Stock vs Mode 2)
    t3 = "3/4  FIELD SPRINT  |  160ms HIGH JITTER (±45ms)  —  MODE 2 (ADAPTIVE INTERP)"
    write_segment(p_f160[0], p_f160[1], 200, 620, step=2, repeat=1, title=t3, badge="1.0x REAL-TIME", y_max=60.0)
    write_segment(p_f160[0], p_f160[1], 535, 585, step=1, repeat=2, title=t3, badge="0.25x SNAP REPLAY", y_max=60.0)
    write_hold(stills[2], 2.2)

    # Chapter 4: Field Sprint @ 200ms + Loss (Abrupt Stop Overshoot)
    t4 = "4/4  ABRUPT STOP  |  200ms PING + PACKET LOSS  —  MODE 2 (ADAPTIVE INTERP)"
    write_segment(p_f200[0], p_f200[1], 260, 380, step=1, repeat=1, title=t4, badge="0.5x SLOW-MO", y_max=40.0)
    write_hold(stills[3], 2.0)

    # Closing Summary Card (3.5s)
    summary = draw_summary_card([
        ("LAN 0ms — Field Sprint",       "Root 11.6cm | 210 miss", "M1: Root 4.2cm | 1 miss",   "-64% error", "70.8% -> 99.9%"),
        ("Normal 70ms — Field Sprint",   "Root  7.7cm |  72 miss", "M1: Root 3.5cm | 12 miss",  "-55% error", "90.0% -> 98.3%"),
        ("Normal 70ms — Field (Mode 2)", "Root  7.7cm |  72 miss", "M2: Root 3.7cm |  0 miss",  "-52% error", "90.0% -> 100.0%"),
        ("Normal 70ms — Corner Creep",   "Root  3.2cm | Max 22.7", "M1: Root 1.9cm | Max 13.7", "-41% error", "100.0% (0 miss)"),
        ("Jitter 160ms — Field Sprint",  "Root  7.5cm | Max 55.3", "M2: Root 4.7cm | Max 27.3", "-37% (-51% max)", "90.5% -> 98.6%"),
        ("Loss 200ms — Field Sprint",    "Root  6.6cm |  45 miss", "M2: Root 5.6cm | 18 miss",  "-15% error", "93.7% -> 97.5%"),
    ])
    write_hold(summary, 3.8)

    proc.stdin.close()
    rc = proc.wait()
    if rc != 0:
        print(f"ffmpeg failed rc={rc}", file=sys.stderr)
        return rc
    print(f"Rendered combined showcase: {out_mp4} ({out_mp4.stat().st_size / (1024 * 1024):.1f} MiB)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1080p60 side-by-side infantry hitbox accuracy comparison.")
    ap.add_argument("--in-root", type=Path, default=DEFAULT_IN_ROOT)
    ap.add_argument("--combined", action="store_true", help="Render combined multi-scenario showcase + worst-moment stills")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_IN_ROOT / "showcase_pack")
    ap.add_argument("--left", help="Left (Stock) run label")
    ap.add_argument("--right", help="Right (PR QoL) run label")
    ap.add_argument("--left-label", default="STOCK PR:BF2")
    ap.add_argument("--right-label", default="PR QoL ENHANCED")
    ap.add_argument("--title", default="PR:BF2 INFANTRY INTERP/EXTRAP COMPARISON")
    ap.add_argument("--out", type=Path)
    args = ap.parse_args()

    if args.combined:
        return build_combined_showcase(args.in_root, args.out_dir)

    if not args.left or not args.right or not args.out:
        ap.error("--left, --right, and --out are required unless --combined is specified")

    left = load_run(args.in_root, args.left, args.left_label)
    right = load_run(args.in_root, args.right, args.right_label)
    n_min = min(len(left.frames), len(right.frames))
    y_max = max(35.0, min(60.0, float(max(np.max(left.root_err_cm), np.max(right.root_err_cm)) * 1.15)))

    args.out.parent.mkdir(parents=True, exist_ok=True)
    ffmpeg_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(FPS),
        "-i", "-",
        "-c:v", "libx264", "-preset", "medium", "-crf", "17", "-pix_fmt", "yuv420p",
        "-movflags", "+faststart",
        str(args.out),
    ]
    proc = subprocess.Popen(ffmpeg_cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None

    canvas = np.zeros((H, W, 3), dtype=np.uint8)
    # Segment 1: 1.0x real-time (120fps source -> step 2 -> 60fps output)
    for i in range(0, n_min, 2):
        idx_r = int(np.argmin(np.abs(right.time_s - left.time_s[i])))
        img = draw_frame(canvas, left, right, i, idx_r, args.title, "1.0x REAL-TIME", y_max)
        proc.stdin.write(img.tobytes())

    # Segment 2: 0.5x slow motion over the peak sprint/peek window (frames 60..360 -> 300 frames = 5s @ 60fps)
    s0 = min(60, n_min - 1)
    s1 = min(360, n_min)
    for i in range(s0, s1):
        idx_r = int(np.argmin(np.abs(right.time_s - left.time_s[i])))
        img = draw_frame(canvas, left, right, i, idx_r, args.title, "0.5x SLOW MOTION", y_max)
        proc.stdin.write(img.tobytes())

    proc.stdin.close()
    rc = proc.wait()
    if rc != 0:
        print(f"ffmpeg failed rc={rc}", file=sys.stderr)
        return rc
    print(f"Rendered comparison video: {args.out} ({args.out.stat().st_size / (1024*1024):.1f} MiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
