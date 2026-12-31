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
        ctx.rectangle(x0 + 8, VID_Y + 6, 408, 134)
        ctx.fill()
        ctx.set_source_rgba(*accent, 0.95)
        ctx.rectangle(x0 + 8, VID_Y + 6, 5, 134)
        ctx.fill()
        ctx.set_source_rgba(*C_LINE, 0.35)
        ctx.set_line_width(1.0)
        ctx.rectangle(x0 + 8, VID_Y + 6, 408, 134)
        ctx.stroke()

        ctx.set_font_size(18)
        ctx.set_source_rgba(*accent, 1.0)
        ctx.move_to(x0 + 24, VID_Y + 32)
        ctx.show_text(run.display_label)

        ctx.set_font_size(15)
        ctx.set_source_rgba(*C_TEXT_HI, 1.0)
        ctx.move_to(x0 + 24, VID_Y + 60)
        ctx.show_text(
            f"Root Err: {run.root_err_cm[idx]:4.1f} cm   Head: {run.head_err_cm[idx]:4.1f} cm"
        )
        ctx.set_font_size(14)
        ctx.set_source_rgba(*C_TEXT_MID, 1.0)
        ctx.move_to(x0 + 24, VID_Y + 86)
        ctx.show_text(
            f"Mode: {mode_label(run.pred_state[idx]):6s}   Srv Interp: {run.srv_interp_ms[idx]:3.0f} ms"
        )
        hit_ok = bool(run.hit_agree[idx])
        ctx.set_source_rgba(*(C_GREEN if hit_ok else C_RED), 1.0)
        ctx.move_to(x0 + 24, VID_Y + 112)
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


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1080p60 side-by-side infantry hitbox accuracy comparison.")
    ap.add_argument("--in-root", type=Path, default=DEFAULT_IN_ROOT)
    ap.add_argument("--left", required=True, help="Left (Stock) run label")
    ap.add_argument("--right", required=True, help="Right (PR QoL) run label")
    ap.add_argument("--left-label", default="STOCK PR:BF2")
    ap.add_argument("--right-label", default="PR QoL ENHANCED")
    ap.add_argument("--title", default="PR:BF2 INFANTRY INTERP/EXTRAP COMPARISON")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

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
