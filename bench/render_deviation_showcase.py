#!/usr/bin/env python3
"""1080p60 master explainer video compositor for Project Reality: BF2 weapon deviation.

Reads live 1280x720@60fps retail PRBF2.exe captures + frame-synced deviation_trace.csv
and per-projectile deviation_shots.csv from bench/results/deviation_showcase/ and renders
a crisp 1920x1080@60fps flat PR-HUD technical guide covering:
  - Opening Formula & Gaussian Cone Card
  - Ch 1: Rifle Cadence — Paced 1-Taps vs Rapid Spam vs 3-Round Bursts (M4A1 ACOG)
  - Ch 2: Full Auto vs Controlled Bursts vs Semi-Auto (AK-74M 1P78)
  - Ch 3: Hipfire vs ADS — Instant Tick-1 3.3x Shrink (M4A1 Aimpoint)
  - Ch 4: Stances, Movement, Turning & The 5-Second Prone Trap (M4A1 ACOG)
  - Ch 5: Heavy Weapons — LMG Undeployed vs Deployed Bipod (M249 SAW ELCAN)
  - Ch 6: Weapon Classes — Beretta M92FS Pistol (4.76x ADS) & Mossberg 590 Buckshot
  - Ch 7: Overlooked & Min-Max Mechanics — Live Engine Proof
  - Closing Cards: Min-Max Cheat Sheet & Close / Mid / Long Range Mastery Playbook

Usage:
  python3 bench/render_deviation_showcase.py
  python3 bench/render_deviation_showcase.py --out bench/videos/prbf2_deviation_showcase_1080p60.mp4
"""

from __future__ import annotations

import argparse
import csv
import math
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import cairo
import numpy as np
from PIL import Image

BENCH_DIR = Path(__file__).resolve().parent
DEFAULT_IN_ROOT = BENCH_DIR / "results" / "deviation_showcase"
DEFAULT_OUT_MP4 = BENCH_DIR / "videos" / "prbf2_deviation_showcase_1080p60.mp4"

W, H = 1920, 1080
FPS = 60

# Layout geometry (exact 1:1 1280x720 live viewport!)
TOP_H = 64
VID_W, VID_H = 1280, 720
VID_Y = TOP_H                   # 64 .. 784
SIDE_X = VID_W                  # 1280 .. 1920 (640px wide)
SIDE_W = W - SIDE_X
BOT_Y = VID_Y + VID_H           # 784 .. 1080 (296px tall)
BOT_H = H - BOT_Y

# Flat PR Tactical Gunmetal + Blue Palette
C_BG       = (0.043, 0.055, 0.075)   # #0B0E13
C_PANEL    = (0.062, 0.079, 0.106)   # #10141B
C_PANEL_DK = (0.036, 0.047, 0.066)   # #090C11
C_LINE     = (0.420, 0.525, 0.650)   # #6B86A6
C_BLUE     = (0.255, 0.655, 0.985)   # #41A7FB
C_CYAN     = (0.180, 0.910, 0.870)   # #2EE8DE
C_AMBER    = (0.955, 0.745, 0.285)   # #F4BE49
C_ORANGE   = (0.970, 0.520, 0.240)   # #F7853D
C_RED      = (0.935, 0.345, 0.320)   # #EF5852
C_GREEN    = (0.310, 0.875, 0.545)   # #4FDF8B
C_PURPLE   = (0.720, 0.490, 0.960)   # #B87DF5
C_TEXT_HI  = (0.955, 0.970, 0.992)
C_TEXT_MID = (0.760, 0.820, 0.890)
C_TEXT_LO  = (0.545, 0.625, 0.715)

FONT = "DejaVu Sans Mono"


@dataclass
class ShotRecord:
    seq: int
    video_frame: int
    time_s: float
    rel_tick: int
    phase_id: int
    dev_at_shot: float
    dev_right_cm40: float
    dev_up_cm40: float
    total_right_cm40: float
    total_up_cm40: float
    pose: int
    zoomed: int


@dataclass
class ScenarioRun:
    name: str
    frames: list[np.ndarray]
    time_s: np.ndarray
    rel_tick: np.ndarray
    phase_id: np.ndarray
    deviation: np.ndarray
    min_dev: np.ndarray
    fire_dev: np.ndarray
    speed_dev: np.ndarray
    turn_dev: np.ndarray
    misc_dev: np.ndarray
    fire_dev_max: np.ndarray
    speed_dev_max: np.ndarray
    turn_dev_max: np.ndarray
    misc_dev_max: np.ndarray
    pose_mod: np.ndarray
    zoom_mod: np.ndarray
    zoomed: np.ndarray
    pose: np.ndarray
    firing: np.ndarray
    shot_count: np.ndarray
    shots: list[ShotRecord]


def decode_frames(mp4_path: Path) -> list[np.ndarray]:
    raw = subprocess.check_output([
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", str(mp4_path),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
    ])
    fb = VID_W * VID_H * 3
    n = len(raw) // fb
    return [
        np.frombuffer(raw, dtype=np.uint8, count=fb, offset=i * fb).reshape((VID_H, VID_W, 3))
        for i in range(n)
    ]


def load_run(in_root: Path, name: str) -> ScenarioRun:
    run_dir = in_root / name
    mp4 = in_root / f"{name}_raw.mp4"
    trace_p = run_dir / "deviation_trace.csv"
    shots_p = run_dir / "deviation_shots.csv"
    if not mp4.is_file() or not trace_p.is_file():
        raise FileNotFoundError(f"Missing capture artifacts for {name} in {in_root}")

    rows = list(csv.DictReader(trace_p.open("r", encoding="utf-8", newline="")))
    frames = decode_frames(mp4)
    n = min(len(rows), len(frames))
    rows = rows[:n]
    frames = frames[:n]

    shots: list[ShotRecord] = []
    if shots_p.is_file():
        for r in csv.DictReader(shots_p.open("r", encoding="utf-8", newline="")):
            shots.append(ShotRecord(
                seq=int(r["shot_seq"]),
                video_frame=int(r["video_frame"]),
                time_s=float(r["time_ms"]) * 0.001,
                rel_tick=int(r["rel_tick"]),
                phase_id=int(r["phase_id"]),
                dev_at_shot=float(r["dev_at_shot"]),
                dev_right_cm40=float(r["dev_only_right_cm40"]),
                dev_up_cm40=float(r["dev_only_up_cm40"]),
                total_right_cm40=float(r["total_right_cm40"]),
                total_up_cm40=float(r["total_up_cm40"]),
                pose=int(r["pose"]),
                zoomed=int(r["zoomed"]),
            ))

    def col_f(k: str) -> np.ndarray:
        return np.array([float(r[k]) for r in rows], dtype=np.float64)

    def col_i(k: str) -> np.ndarray:
        return np.array([int(r[k]) for r in rows], dtype=np.int32)

    return ScenarioRun(
        name=name,
        frames=frames,
        time_s=col_f("time_ms") * 0.001,
        rel_tick=col_i("rel_tick"),
        phase_id=col_i("phase_id"),
        deviation=col_f("deviation"),
        min_dev=col_f("min_dev"),
        fire_dev=col_f("fire_dev"),
        speed_dev=col_f("speed_dev"),
        turn_dev=col_f("turn_dev"),
        misc_dev=col_f("misc_dev"),
        fire_dev_max=col_f("fire_dev_max"),
        speed_dev_max=col_f("speed_dev_max"),
        turn_dev_max=col_f("turn_dev_max"),
        misc_dev_max=col_f("misc_dev_max"),
        pose_mod=col_f("pose_mod"),
        zoom_mod=col_f("zoom_mod"),
        zoomed=col_i("zoomed"),
        pose=col_i("pose"),
        firing=col_i("firing"),
        shot_count=col_i("shot_count"),
        shots=shots,
    )


# ---------------------------------------------------------------------------
# Cairo Drawing Primitives
# ---------------------------------------------------------------------------
def draw_text(
    ctx: cairo.Context,
    text: str,
    x: float,
    y: float,
    size: float,
    color: tuple[float, float, float],
    *,
    alpha: float = 1.0,
    bold: bool = False,
    align: str = "left",
    shadow: bool = False,
) -> float:
    ctx.select_font_face(
        FONT,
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
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.80 * alpha)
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
    *,
    bg: tuple[float, float, float] = C_PANEL,
    bg_alpha: float = 0.96,
    border_alpha: float = 0.35,
    top_accent: tuple[float, float, float] | None = None,
    left_accent: tuple[float, float, float] | None = None,
) -> None:
    ctx.rectangle(x, y, w, h)
    ctx.set_source_rgba(bg[0], bg[1], bg[2], bg_alpha)
    ctx.fill()
    ctx.rectangle(x + 0.5, y + 0.5, w - 1.0, h - 1.0)
    ctx.set_source_rgba(C_LINE[0], C_LINE[1], C_LINE[2], border_alpha)
    ctx.set_line_width(1.0)
    ctx.stroke()
    if top_accent is not None:
        ctx.rectangle(x, y, w, 2.5)
        ctx.set_source_rgba(*top_accent, 0.95)
        ctx.fill()
    if left_accent is not None:
        ctx.rectangle(x, y, 3.5, h)
        ctx.set_source_rgba(*left_accent, 0.95)
        ctx.fill()


def dev_heat_color(dev: float) -> tuple[float, float, float]:
    if dev > 0.70:
        return C_RED
    if dev > 0.22:
        return C_AMBER
    return C_CYAN


def pose_name(p: int) -> str:
    return {0: "STAND", 1: "CROUCH", 2: "PRONE", 3: "SWIM"}.get(int(p), "STAND")


# ---------------------------------------------------------------------------
# Chapter Metadata & Annotations
# ---------------------------------------------------------------------------
CHAPTERS: list[dict[str, Any]] = [
    {
        "name": "m4_cadence",
        "badge": "CH 1/7",
        "title": "RIFLE CADENCE: 1-TAPS vs SPAM vs 3-RD BURSTS",
        "weapon": "M4A1 ACOG 4x  |  minDev 0.255  |  fireDev +0.484 / -0.0224/tick (0.72s reset)",
        "y_max": 0.90,
        "target_half_cm": 65.0,
        "phase_labels": {
            1: ("PHASE 1: PACED 1-TAPS (0.93s)", C_CYAN),
            2: ("PHASE 2: RAPID SPAM (0.20s -> MAX BLOOM!)", C_RED),
            3: ("PHASE 3: 3-RD BURSTS (900 RPM, NO MID-BURST DECAY)", C_AMBER),
        },
        "events": [
            (30, "1-TAPS", C_CYAN),
            (158, "RAPID SPAM", C_RED),
            (258, "3-RD BURSTS", C_AMBER),
        ],
        "takeaways": [
            "Shot #1 always uses PRE-shot deviation (0.117)",
            "Paced 1-taps (>0.72s) fully drain fireDev -> 0",
            "Rapid spam staircases straight to fireDevMax",
            "During 3-rd burst, firing=1 FREEZES decay!",
            "Shot #3 of a burst hits 5x wider than Shot #1",
        ],
    },
    {
        "name": "m240b_gpmg",
        "badge": "CH 2/7",
        "title": "FULL AUTO vs BURSTS + 59x VERTICAL TURN ASYMMETRY",
        "weapon": "M240B ELCAN 7.62mm GPMG  |  600 RPM  |  pitchAdd 0.594 vs yawAdd 0.0101 (59x!)",
        "y_max": 5.00,
        "target_half_cm": 110.0,
        "phase_labels": {
            1: ("PHASE 1: CONTROLLED 3-4 RD AUTO BURSTS (CLEAN RESET)", C_CYAN),
            2: ("PHASE 2: FULL-AUTO HOLD (if !firing FREEZES DECAY!)", C_RED),
            3: ("PHASE 3: FAST 62° HORIZ SWEEP -> yawAdd=0.0101 (turnDev=0.00!)", C_GREEN),
            4: ("PHASE 4: 17° VERTICAL SWEEP -> pitchAdd=0.594 (turnDev=2.28 MAX!)", C_PURPLE),
        },
        "events": [
            (55, "AUTO BURSTS", C_CYAN),
            (192, "FULL AUTO HOLD", C_RED),
            (298, "62° HORIZ (0!)", C_GREEN),
            (350, "17° VERT (59x!)", C_PURPLE),
        ],
        "takeaways": [
            "Engine rule: if (!firing) fireDev -= fireDevSub",
            "Holding LMB pins fireDev at ceiling permanently",
            "HIDDEN TWEAK: GPMG pitchAdd is 59x yawAdd!",
            "62° fast horizontal sweep adds 0.000 turnDev!",
            "17° vertical sweep pegs turnDev to 2.28 (20x cone!)",
        ],
    },
    {
        "name": "ads_vs_hip",
        "badge": "CH 3/7",
        "title": "HIPFIRE vs ADS: INSTANT TICK-1 3.3x SHRINK",
        "weapon": "M4A1 Aimpoint 1x  |  devModZoom = 0.30  |  zoomDelay = 0.40s",
        "y_max": 2.20,
        "target_half_cm": 95.0,
        "phase_labels": {
            1: ("PHASE 1: STANDING HIPFIRE (zoomMod = 1.00x)", C_RED),
            2: ("PHASE 2: STANDING ADS (zoomMod = 0.30x -> 3.33x TIGHTER!)", C_CYAN),
        },
        "events": [
            (15, "HIPFIRE (1.0x)", C_RED),
            (124, "RMB -> TICK-1 0.30x!", C_CYAN),
            (155, "ADS SHOTS", C_GREEN),
        ],
        "takeaways": [
            "ADS multiplies ENTIRE deviation sum by 0.30x",
            "Cone area shrinks by 11.1x (3.33x radius drop!)",
            "OVERLOOKED: setZoom(1) fires on TICK 1 of RMB!",
            "0.30x applies 367ms BEFORE zoomDelay finishes",
            "Flash-ADS in CQB beats hipfire on frame 1!",
        ],
    },
    {
        "name": "stances_move",
        "badge": "CH 4/7",
        "title": "STANCES, MOVEMENT, FLICKS & THE 5-SEC PRONE TRAP",
        "weapon": "M4A1 ACOG 4x  |  Stand 1.52x / Crouch 1.14x / Prone 1.00x  |  miscDev 10.56",
        "y_max": 4.00,
        "target_half_cm": 115.0,
        "phase_labels": {
            1: ("PHASE 1: STANDING ADS (1.52x)", C_BLUE),
            2: ("PHASE 2: CROUCHING -> ZERO PENALTY, INSTANT -25%!", C_GREEN),
            3: ("PHASE 3: STRAFING (speedDev RISES WITHOUT DECAY)", C_AMBER),
            4: ("PHASE 4: FAST MOUSE FLICK (turnDev SPIKE)", C_PURPLE),
            5: ("PHASE 5: PRONE TRAP! +10.56 miscDev -> 5.00s SETTLE!", C_RED),
            6: ("PHASE 6: PRONE GET-UP (Z) & JUMP (+10.56 + STAND 1.52x)", C_RED),
        },
        "events": [
            (58, "CROUCH (0 PEN!)", C_GREEN),
            (125, "STRAFE", C_AMBER),
            (225, "FLICK", C_PURPLE),
            (270, "PRONE (+10.56!)", C_RED),
            (432, "PRONE SETTLED", C_CYAN),
            (505, "JUMP!", C_RED),
        ],
        "takeaways": [
            "Crouch does NOT trigger miscDev: instant -25%!",
            "Going Prone sets wantsProne -> +10.56 miscDev!",
            "Prone takes 150 ticks (5.00s!) to fully settle",
            "Shooting mid-prone throws bullets meters wide",
            "Once settled, Prone ADS (0.077) is 33% tighter",
        ],
    },
    {
        "name": "m249_bipod",
        "badge": "CH 5/7",
        "title": "LMG FULL AUTO: UNDEPLOYED vs BIPOD DEPLOYED",
        "weapon": "M249 SAW ELCAN 900 RPM  |  Undep min 0.392 (+0.576) vs Dep min 0.152 (+0.135)",
        "y_max": 1.20,
        "target_half_cm": 90.0,
        "phase_labels": {
            1: ("PHASE 1: STANDING UNDEPLOYED FULL AUTO (dev = 0.745!)", C_RED),
            2: ("PHASE 2: PRONE BIPOD DEPLOYED FULL AUTO (dev = 0.228!)", C_CYAN),
        },
        "events": [
            (35, "UNDEP AUTO (0.75)", C_RED),
            (95, "PRONE + SLOT 4 BIPOD", C_AMBER),
            (282, "DEPLOYED AUTO (0.23!)", C_CYAN),
        ],
        "takeaways": [
            "Undeployed M249: 0.392 min x 1.64 Stand + 0.576/rd",
            "Deployed Bipod (Slot 4): 2.6x lower minDev (0.152)",
            "Deployed fireDevAdd is 4.3x smaller (0.135/rd!)",
            "Sustained 900 RPM cone drops 3.3x (0.75 -> 0.23)",
            "BONUS: swapping to Slot 4 after prone skips miscDev!",
        ],
    },
    {
        "name": "pistol_m9",
        "badge": "CH 6A/7",
        "title": "SIDEARM: HUGE HIPFIRE vs 4.76x ADS SHRINK",
        "weapon": "Beretta M92FS 9mm  |  minDev 0.90  |  devModZoom 0.21  |  0.42s fire reset",
        "y_max": 1.80,
        "target_half_cm": 110.0,
        "phase_labels": {
            1: ("PHASE 1: PISTOL HIPFIRE (dev = 1.10 -> HUGE CONE!)", C_RED),
            2: ("PHASE 2: PISTOL ADS (0.21x = 4.76x SHRINK + 0.42s RESET!)", C_CYAN),
        },
        "events": [
            (15, "HIP (dev 1.10!)", C_RED),
            (80, "ADS (0.21x!)", C_CYAN),
            (100, "RAPID ADS", C_GREEN),
        ],
        "takeaways": [
            "Pistols have huge base minDev (0.90 vs 0.25 rifle)",
            "BUT devModZoom = 0.21x (4.76x tighter on ADS!)",
            "Tiny fireDevMax (0.36) resets in just 0.42s",
            "Watch out: 1 tick of WASD maxes pistol speedDev!",
            "Stop moving + ADS -> pistol is shockingly lethal",
        ],
    },
    {
        "name": "shotgun_m590",
        "badge": "CH 6B/7",
        "title": "SHOTGUN: BASE AIM CONE + 9-PELLET BUCKSHOT CLOUD",
        "weapon": "Mossberg 590  |  9 Pellets  |  minDev 0.48 + subProjectileDev 1.00",
        "y_max": 3.50,
        "target_half_cm": 120.0,
        "phase_labels": {
            1: ("PHASE 1: HIPFIRE BUCKSHOT (BASE CONE + 9 PELLETS)", C_AMBER),
            2: ("PHASE 2: ADS BUCKSHOT (TIGHTER CENTER, SAME 1.0 PELLET SPREAD)", C_CYAN),
        },
        "events": [
            (15, "HIP BUCKSHOT", C_AMBER),
            (88, "ADS (0.30x CENTER)", C_CYAN),
        ],
        "takeaways": [
            "Buckshot uses TWO draws: weapon dev + subProjDev",
            "ADS shrinks the pattern CENTER shift by 3.33x",
            "Per-pellet cloud stays fixed at subProjDev = 1.0",
            "QUIRK: Shotgun Prone (1.17x) is WORSE than Crouch!",
            "Always Crouch (1.00x) over Prone with shotguns",
        ],
    },
    {
        "name": "minmax_tricks",
        "badge": "CH 7/7",
        "title": "OVERLOOKED & MIN-MAX MECHANICS (LIVE PROOF!)",
        "weapon": "M4A1 ACOG 4x  |  Knife Prone-Swap  |  Ctrl Get-Up  |  W+A 2.2x  |  Free Track",
        "y_max": 1.00,
        "target_half_cm": 95.0,
        "phase_labels": {
            1: ("TRICK 1: KNIFE PRONE-SWAP -> M4A1 miscDev = 0.000!!", C_GREEN),
            2: ("TRICK 2: PRONE -> CROUCH GET-UP (Ctrl) = ZERO miscDev!!", C_CYAN),
            3: ("TRICK 3A: PURE STRAFE (A) -> speedDev = 0.32", C_AMBER),
            4: ("TRICK 3B: DIAGONAL (W+A) -> speedDev = 0.61 (2x FASTER!)", C_RED),
            5: ("TRICK 4: SMOOTH TRACK = 0.000 turnDev vs FAST FLICK!", C_PURPLE),
        },
        "events": [
            (32, "PRONE ON KNIFE", C_GREEN),
            (118, "M4 misc=0.00!", C_CYAN),
            (170, "Ctrl UP (0!)", C_CYAN),
            (230, "STRAFE A", C_AMBER),
            (296, "W+A (2.2x!)", C_RED),
            (378, "FREE TRACK", C_GREEN),
            (416, "FLICK!", C_PURPLE),
        ],
        "takeaways": [
            "1) Prone while holding Knife/Pistol -> swap back:",
            "   primary skips 5.0s +10.56 penalty (misc=0.00!)",
            "2) Press Ctrl (Crouch) to stand from prone (0 pen!)",
            "3) Avoid W+A diagonal: adds fwd+strafe (2.24x!)",
            "4) Smooth aim below turnDevSub adds 0.000 turnDev",
        ],
    },
]


# ---------------------------------------------------------------------------
# Sidebar Target Silhouette & Formula Renderer
# ---------------------------------------------------------------------------
def draw_human_silhouette_40m(
    ctx: cairo.Context,
    cx: float,
    cy: float,
    px_per_cm: float,
) -> None:
    """Draw an anatomically scaled PR soldier torso+head silhouette centered on chest (0,0 cm)."""
    # Scale reference (cm): chest center=(0,0); head center=(0, +42cm, r=10cm),
    # torso width=44cm (-22..+22), torso y=-28..+28cm, pelvis y=-48..-28cm (w=34cm)
    ctx.save()
    ctx.set_source_rgba(0.24, 0.31, 0.40, 0.42)
    # Head
    ctx.arc(cx, cy - 42.0 * px_per_cm, 10.5 * px_per_cm, 0, 2 * math.pi)
    ctx.fill()
    # Neck
    ctx.rectangle(cx - 5.5 * px_per_cm, cy - 33.0 * px_per_cm, 11.0 * px_per_cm, 8.0 * px_per_cm)
    ctx.fill()
    # Shoulders & Torso
    ctx.rectangle(cx - 22.0 * px_per_cm, cy - 26.0 * px_per_cm, 44.0 * px_per_cm, 52.0 * px_per_cm)
    ctx.fill()
    # Pelvis / upper legs
    ctx.rectangle(cx - 17.0 * px_per_cm, cy + 26.0 * px_per_cm, 34.0 * px_per_cm, 24.0 * px_per_cm)
    ctx.fill()

    # Crisp outline around chest kill-zone
    ctx.set_source_rgba(0.55, 0.68, 0.82, 0.55)
    ctx.set_line_width(1.2)
    ctx.arc(cx, cy - 42.0 * px_per_cm, 10.5 * px_per_cm, 0, 2 * math.pi)
    ctx.stroke()
    ctx.rectangle(cx - 22.0 * px_per_cm, cy - 26.0 * px_per_cm, 44.0 * px_per_cm, 52.0 * px_per_cm)
    ctx.stroke()
    ctx.restore()


def draw_live_frame(
    canvas_rgb: np.ndarray,
    run: ScenarioRun,
    fi: int,
    ch: dict[str, Any],
    speed_label: str,
) -> np.ndarray:
    canvas_rgb[:, :, :] = (11, 14, 19)
    canvas_rgb[VID_Y:VID_Y + VID_H, 0:VID_W] = run.frames[fi]

    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)

    dev = float(run.deviation[fi])
    min_d = float(run.min_dev[fi])
    fire_d = float(run.fire_dev[fi])
    spd_d = float(run.speed_dev[fi])
    trn_d = float(run.turn_dev[fi])
    msc_d = float(run.misc_dev[fi])
    f_max = max(0.1, float(run.fire_dev_max[fi]))
    s_max = max(0.1, float(run.speed_dev_max[fi]))
    t_max_d = max(0.1, float(run.turn_dev_max[fi]))
    m_max = max(0.1, float(run.misc_dev_max[fi]))
    p_mod = float(run.pose_mod[fi])
    z_mod = float(run.zoom_mod[fi])
    zoomed = int(run.zoomed[fi])
    pose = int(run.pose[fi])
    firing = int(run.firing[fi])
    phase = int(run.phase_id[fi])
    heat_col = dev_heat_color(dev)

    # ------------------------------------------------------------------
    # 1. Top Header Bar (y = 0..TOP_H)
    # ------------------------------------------------------------------
    ctx.rectangle(0, 0, W, TOP_H)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.fill()
    ctx.rectangle(0, 0, W, 3.0)
    ctx.set_source_rgba(*C_BLUE, 0.95)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.45)
    ctx.set_line_width(1.2)
    ctx.move_to(0, TOP_H - 0.5)
    ctx.line_to(W, TOP_H - 0.5)
    ctx.stroke()

    # Chapter pill
    draw_panel(ctx, 16, 12, 92, 40, bg=C_PANEL, border_alpha=0.5, left_accent=C_BLUE)
    draw_text(ctx, ch["badge"], 64, 38, 17, C_BLUE, bold=True, align="center")

    draw_text(ctx, ch["title"], 124, 32, 21.5, C_TEXT_HI, bold=True)
    draw_text(ctx, ch["weapon"], 124, 53, 13.0, C_TEXT_MID)

    # Right status pills (Stance, Optic, Speed)
    def draw_pill(px: float, pw: float, label: str, val: str, accent: tuple[float, float, float]) -> None:
        draw_panel(ctx, px, 11, pw, 42, bg=C_PANEL, border_alpha=0.45, top_accent=accent)
        draw_text(ctx, label, px + 10, 26, 10.5, C_TEXT_LO, bold=True)
        draw_text(ctx, val, px + 10, 45, 14.5, accent, bold=True)

    p_col = C_GREEN if pose == 1 else (C_CYAN if pose == 2 else C_TEXT_HI)
    z_col = C_CYAN if zoomed else C_AMBER
    draw_pill(W - 560, 165, "STANCE", f"{pose_name(pose)} {p_mod:.2f}x", p_col)
    draw_pill(W - 383, 165, "OPTIC", f"{'ADS' if zoomed else 'HIP'} {z_mod:.2f}x", z_col)
    draw_pill(W - 206, 190, "PLAYBACK", speed_label, C_AMBER)

    # ------------------------------------------------------------------
    # 2A. Active Phase Banner overlaid cleanly in top-left sky of 1280x720 viewport
    # ------------------------------------------------------------------
    ph_info = ch["phase_labels"].get(phase)
    if ph_info is not None:
        ph_txt, ph_col = ph_info
        ctx.select_font_face(FONT, cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
        ctx.set_font_size(15.5)
        tw = ctx.text_extents(ph_txt).width + 34
        draw_panel(ctx, 16, VID_Y + 14, min(tw, 820), 38, bg=C_PANEL_DK, bg_alpha=0.84, border_alpha=0.50, left_accent=ph_col)
        draw_text(ctx, ph_txt, 32, VID_Y + 39, 15.5, ph_col, bold=True, shadow=True)

    # Compact 3D cone legend bottom-left of viewport
    draw_panel(ctx, 16, VID_Y + VID_H - 42, 468, 30, bg=C_PANEL_DK, bg_alpha=0.78, border_alpha=0.35)
    draw_text(ctx, "SOLID RING: 1σ (39%)   DASHED: 2σ (86.5%)   DOTS: 40m IMPACTS", 28, VID_Y + VID_H - 22, 11.8, C_TEXT_MID, bold=True)

    # ------------------------------------------------------------------
    # 2B. Right Sidebar: Formula Engine Inspector + 40m Silhouette Target
    # ------------------------------------------------------------------
    ctx.rectangle(SIDE_X, VID_Y, SIDE_W, VID_H)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.55)
    ctx.set_line_width(1.5)
    ctx.move_to(SIDE_X + 0.5, VID_Y)
    ctx.line_to(SIDE_X + 0.5, BOT_Y)
    ctx.stroke()

    # Panel 1: Formula Breakdown (y = 74 .. 384)
    fx, fy, fw, fh = SIDE_X + 14, VID_Y + 10, SIDE_W - 28, 310
    draw_panel(ctx, fx, fy, fw, fh, bg=C_PANEL, border_alpha=0.40, top_accent=heat_col)
    draw_text(ctx, "LIVE SOLDIERDEVIATIONCOMP ENGINE (30 Hz)", fx + 14, fy + 24, 13.5, C_TEXT_HI, bold=True)
    draw_text(ctx, "DEV = (min + fire + speed + turn + misc) × pose × zoom", fx + 14, fy + 44, 12.2, C_BLUE, bold=True)

    # 5 horizontal component bars
    bars = [
        ("BASE  minDev", min_d, max(1.0, min_d * 1.2), C_BLUE, ""),
        ("FIRE  fireDev", fire_d, f_max, C_ORANGE, "FROZEN!" if firing else ""),
        ("MOVE  speedDev", spd_d, s_max, C_GREEN, ""),
        ("TURN  turnDev", trn_d, t_max_d, C_PURPLE, ""),
        ("MISC  miscDev", msc_d, m_max, C_RED, f"{msc_d / (0.0704 * 30.0):.1f}s left" if msc_d > 0.05 else ""),
    ]
    by = fy + 64
    bar_x = fx + 152
    bar_w = 270
    for lbl, val, vmax, col, extra in bars:
        draw_text(ctx, lbl, fx + 14, by + 15, 13.0, C_TEXT_MID, bold=True)
        # Track
        ctx.rectangle(bar_x, by + 2, bar_w, 17)
        ctx.set_source_rgba(*C_PANEL_DK, 0.95)
        ctx.fill()
        frac = min(1.0, max(0.0, val / max(vmax, 1e-4)))
        if frac > 0.002:
            ctx.rectangle(bar_x, by + 2, bar_w * frac, 17)
            ctx.set_source_rgba(*col, 0.92)
            ctx.fill()
        ctx.rectangle(bar_x + 0.5, by + 2.5, bar_w - 1.0, 16)
        ctx.set_source_rgba(*C_LINE, 0.35)
        ctx.set_line_width(1.0)
        ctx.stroke()
        draw_text(ctx, f"{val:5.3f}", bar_x + bar_w + 12, by + 15, 13.5, C_TEXT_HI if val > 0.001 else C_TEXT_LO, bold=True)
        if extra:
            draw_text(ctx, extra, fx + fw - 12, by + 15, 12.0, col, bold=True, align="right")
        by += 29

    # Total effective deviation + angular & metric spread box
    ty = by + 8
    draw_panel(ctx, fx + 12, ty, fw - 24, 82, bg=C_PANEL_DK, border_alpha=0.45, left_accent=heat_col)
    rad2_40m_cm = dev * 2.0 * 40.2   # 1% * 40.2m * 2sigma -> cm
    rad2_100m_cm = dev * 2.0 * 100.0
    deg_2sig = dev * 2.0 * 0.57296
    draw_text(ctx, "EFFECTIVE m_deviation", fx + 26, ty + 22, 11.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{dev:.4f}", fx + 26, ty + 58, 30.0, heat_col, bold=True)
    draw_text(ctx, f"2σ Cone:  ±{deg_2sig:4.2f}°", fx + 230, ty + 26, 13.5, C_TEXT_HI, bold=True)
    draw_text(ctx, f"@ 40m:    ±{rad2_40m_cm:5.1f} cm", fx + 230, ty + 48, 13.5, C_AMBER, bold=True)
    draw_text(ctx, f"@ 100m:   ±{rad2_100m_cm:5.0f} cm ({rad2_100m_cm/100.0:.2f}m)", fx + 230, ty + 70, 13.5, C_TEXT_MID, bold=True)

    # Panel 2: Live 40m Human-Silhouette Dispersion Target (y = 394 .. 774)
    tx, ty2, tw2, th2 = SIDE_X + 14, fy + fh + 10, SIDE_W - 28, VID_H - fh - 28
    draw_panel(ctx, tx, ty2, tw2, th2, bg=C_PANEL, border_alpha=0.40, top_accent=C_CYAN)
    draw_text(ctx, "40m TARGET DISPERSION (TRUE HUMAN SCALE)", tx + 14, ty2 + 23, 13.5, C_TEXT_HI, bold=True)

    # Target canvas inside right panel
    half_cm = float(ch["target_half_cm"])
    plot_r_px = 148.0
    tcx = tx + 186.0
    tcy = ty2 + 198.0
    px_per_cm = plot_r_px / half_cm

    # Dark circular/square range card background
    ctx.save()
    ctx.rectangle(tx + 18, ty2 + 34, 336, 326)
    ctx.clip()
    ctx.set_source_rgba(*C_PANEL_DK, 0.98)
    ctx.rectangle(tx + 18, ty2 + 34, 336, 326)
    ctx.fill()

    # Range grid rings (25cm, 50cm, 100cm)
    for cm in (25, 50, 75, 100):
        r_px = cm * px_per_cm
        if r_px > plot_r_px + 20:
            continue
        ctx.set_source_rgba(*C_LINE, 0.22)
        ctx.set_line_width(1.0)
        ctx.arc(tcx, tcy, r_px, 0, 2 * math.pi)
        ctx.stroke()
        draw_text(ctx, f"{cm}cm", tcx + 4, tcy - r_px + 12, 9.5, C_TEXT_LO)

    # Crosshair axes
    ctx.set_source_rgba(*C_LINE, 0.25)
    ctx.set_line_width(1.0)
    ctx.move_to(tx + 18, tcy)
    ctx.line_to(tx + 354, tcy)
    ctx.move_to(tcx, ty2 + 34)
    ctx.line_to(tcx, ty2 + 360)
    ctx.stroke()

    # True-scale human silhouette at 40m!
    draw_human_silhouette_40m(ctx, tcx, tcy, px_per_cm)

    # Live 2-sigma and 1-sigma cone circles at 40m
    r1_px = (dev * 1.0 * 40.2) * px_per_cm
    r2_px = (dev * 2.0 * 40.2) * px_per_cm
    if r2_px >= 1.5:
        ctx.set_source_rgba(*heat_col, 0.13)
        ctx.arc(tcx, tcy, min(r2_px, 400.0), 0, 2 * math.pi)
        ctx.fill()
        ctx.set_source_rgba(*heat_col, 0.85)
        ctx.set_line_width(1.8)
        ctx.set_dash([6.0, 4.0])
        ctx.arc(tcx, tcy, min(r2_px, 400.0), 0, 2 * math.pi)
        ctx.stroke()
        ctx.set_dash([])
    if r1_px >= 1.0:
        ctx.set_source_rgba(*heat_col, 0.95)
        ctx.set_line_width(1.6)
        ctx.arc(tcx, tcy, min(r1_px, 400.0), 0, 2 * math.pi)
        ctx.stroke()

    # Plot real live shots from active phase up to current frame!
    phase_shots = [s for s in run.shots if s.phase_id == phase and s.video_frame <= fi]
    if not phase_shots:
        # Show recent shots if between phase clear
        phase_shots = [s for s in run.shots if s.video_frame <= fi and (fi - s.video_frame) < 180]
    for s in phase_shots:
        sx = tcx + s.dev_right_cm40 * px_per_cm
        sy = tcy - s.dev_up_cm40 * px_per_cm
        is_fresh = (fi - s.video_frame) < 10
        rad = 5.0 if is_fresh else 3.6
        ctx.set_source_rgba(0.03, 0.04, 0.06, 0.95)
        ctx.arc(sx, sy, rad + 1.2, 0, 2 * math.pi)
        ctx.fill()
        ctx.set_source_rgba(*(C_AMBER if is_fresh else C_ORANGE), 0.95)
        ctx.arc(sx, sy, rad, 0, 2 * math.pi)
        ctx.fill()
    ctx.restore()

    ctx.rectangle(tx + 18.5, ty2 + 34.5, 335, 325)
    ctx.set_source_rgba(*C_LINE, 0.40)
    ctx.set_line_width(1.0)
    ctx.stroke()

    # Right stats column beside the 40m target plot
    rx = tx + 368
    ry = ty2 + 54
    draw_text(ctx, "PHASE SHOTS", rx, ry, 11.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{len(phase_shots)}", rx, ry + 26, 24.0, C_TEXT_HI, bold=True)

    if phase_shots:
        rads = [math.hypot(s.dev_right_cm40, s.dev_up_cm40) for s in phase_shots]
        mean_r = float(np.mean(rads))
        max_r = float(np.max(rads))
        # Torso hit check: |x|<=22cm & -26<=y<=26cm, or head within r=10.5 around (0, +42)
        hits = sum(
            1 for s in phase_shots
            if (abs(s.dev_right_cm40) <= 22.0 and -26.0 <= s.dev_up_cm40 <= 26.0)
            or (math.hypot(s.dev_right_cm40, s.dev_up_cm40 - 42.0) <= 10.5)
        )
        hit_pct = 100.0 * hits / len(phase_shots)
    else:
        mean_r, max_r, hit_pct = 0.0, 0.0, 0.0

    draw_text(ctx, "MEAN RADIAL", rx, ry + 64, 11.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{mean_r:4.1f} cm", rx, ry + 88, 19.0, C_AMBER, bold=True)

    draw_text(ctx, "MAX OUTLIER", rx, ry + 124, 11.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{max_r:4.1f} cm", rx, ry + 148, 19.0, C_ORANGE, bold=True)

    draw_text(ctx, "40m TORSO HIT%", rx, ry + 184, 11.5, C_TEXT_LO, bold=True)
    hcol = C_GREEN if hit_pct >= 80 else (C_AMBER if hit_pct >= 50 else C_RED)
    draw_text(ctx, f"{hit_pct:5.1f}%" if phase_shots else "--", rx, ry + 208, 21.0, hcol, bold=True)

    draw_text(ctx, "Silhouette:", rx, ry + 252, 11.0, C_TEXT_LO)
    draw_text(ctx, "44x52cm chest", rx, ry + 269, 11.5, C_TEXT_MID)
    draw_text(ctx, "21cm head @40m", rx, ry + 286, 11.5, C_TEXT_MID)

    # ------------------------------------------------------------------
    # 3. Bottom Strip: Timeline Chart + Key Takeaways (y = 784 .. 1080)
    # ------------------------------------------------------------------
    ctx.rectangle(0, BOT_Y, W, BOT_H)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.55)
    ctx.set_line_width(1.5)
    ctx.move_to(0, BOT_Y + 0.5)
    ctx.line_to(W, BOT_Y + 0.5)
    ctx.stroke()

    # Timeline graph box
    gx, gy, gw, gh = 72, BOT_Y + 40, 1272, BOT_H - 64
    draw_panel(ctx, gx, gy, gw, gh, bg=C_PANEL_DK, border_alpha=0.45)
    draw_text(ctx, "LIVE EFFECTIVE DEVIATION TIMELINE (m_deviation)  —  SHADED BY SOURCE + SHOT TICKS", gx, BOT_Y + 24, 13.0, C_TEXT_HI, bold=True)

    y_max = float(ch["y_max"])
    t_max = max(float(run.time_s[-1]), 1.0)
    tick_max = max(int(run.rel_tick[-1]), 1)

    # Horizontal grid
    step_y = 0.2 if y_max <= 1.0 else (0.5 if y_max <= 2.2 else 1.0)
    yv = 0.0
    while yv <= y_max + 1e-4:
        yy = gy + gh - (yv / y_max) * gh
        ctx.set_source_rgba(*C_LINE, 0.20)
        ctx.set_line_width(1.0)
        ctx.move_to(gx, yy)
        ctx.line_to(gx + gw, yy)
        ctx.stroke()
        draw_text(ctx, f"{yv:4.1f}", gx - 10, yy + 4, 11.5, C_TEXT_LO, align="right")
        yv += step_y

    # Plot scaled component contributions (effective contribution = comp * poseMod * zoomMod)
    mult = run.pose_mod * run.zoom_mod
    n_pts = len(run.time_s)
    xs = gx + (run.time_s / t_max) * gw

    def fill_band(lo: np.ndarray, hi: np.ndarray, col: tuple[float, float, float], alpha: float) -> None:
        ctx.save()
        ctx.rectangle(gx, gy, gw, gh)
        ctx.clip()
        ctx.move_to(xs[0], gy + gh - (min(float(hi[0]), y_max) / y_max) * gh)
        for i in range(1, n_pts, 2):
            ctx.line_to(xs[i], gy + gh - (min(float(hi[i]), y_max) / y_max) * gh)
        ctx.line_to(xs[-1], gy + gh - (min(float(hi[-1]), y_max) / y_max) * gh)
        for i in range(n_pts - 1, -1, -2):
            ctx.line_to(xs[i], gy + gh - (min(float(lo[i]), y_max) / y_max) * gh)
        ctx.close_path()
        ctx.set_source_rgba(*col, alpha)
        ctx.fill()
        ctx.restore()

    c0 = np.zeros(n_pts)
    c1 = run.min_dev * mult
    c2 = c1 + run.fire_dev * mult
    c3 = c2 + run.speed_dev * mult
    c4 = c3 + run.turn_dev * mult
    c5 = c4 + run.misc_dev * mult

    fill_band(c0, c1, C_BLUE, 0.22)
    fill_band(c1, c2, C_ORANGE, 0.34)
    fill_band(c2, c3, C_GREEN, 0.34)
    fill_band(c3, c4, C_PURPLE, 0.36)
    fill_band(c4, c5, C_RED, 0.38)

    # Total deviation crisp foreground line
    ctx.save()
    ctx.rectangle(gx, gy, gw, gh)
    ctx.clip()
    ctx.set_source_rgba(*C_TEXT_HI, 0.96)
    ctx.set_line_width(2.2)
    for i in range(0, n_pts, 2):
        yy = gy + gh - (min(float(run.deviation[i]), y_max) / y_max) * gh
        if i == 0:
            ctx.move_to(xs[i], yy)
        else:
            ctx.line_to(xs[i], yy)
    ctx.stroke()
    ctx.restore()

    # Shot ticks along top of graph
    for s in run.shots:
        sx = gx + (s.time_s / t_max) * gw
        ctx.set_source_rgba(*C_AMBER, 0.72)
        ctx.set_line_width(1.3)
        ctx.move_to(sx, gy + 1)
        ctx.line_to(sx, gy + 11)
        ctx.stroke()

    # Event callout markers (auto-stagger vertically when labels are horizontally close)
    last_ex = -999.0
    stagger = False
    for ev_tick, ev_lbl, ev_col in ch["events"]:
        ex = gx + (min(ev_tick, tick_max) / tick_max) * gw
        if ex - last_ex < 115.0:
            stagger = not stagger
        else:
            stagger = False
        last_ex = ex
        ctx.set_source_rgba(*ev_col, 0.45)
        ctx.set_line_width(1.0)
        ctx.set_dash([3.0, 3.0])
        ctx.move_to(ex, gy + 14)
        ctx.line_to(ex, gy + gh)
        ctx.stroke()
        ctx.set_dash([])
        draw_text(ctx, ev_lbl, ex + 4, gy + (40 if stagger else 26), 10.5, ev_col, bold=True, shadow=True)

    # Playhead
    px_now = gx + (float(run.time_s[fi]) / t_max) * gw
    ctx.set_source_rgba(*C_CYAN, 0.95)
    ctx.set_line_width(2.0)
    ctx.move_to(px_now, gy)
    ctx.line_to(px_now, gy + gh)
    ctx.stroke()

    # Compact color legend under chart
    lx = gx
    for leg_txt, leg_col in [("BASE", C_BLUE), ("FIRE", C_ORANGE), ("MOVE", C_GREEN), ("TURN", C_PURPLE), ("MISC (PRONE/JUMP)", C_RED)]:
        ctx.set_source_rgba(*leg_col, 0.9)
        ctx.rectangle(lx, gy + gh + 8, 12, 10)
        ctx.fill()
        w_t = draw_text(ctx, leg_txt, lx + 17, gy + gh + 17, 11.0, C_TEXT_MID, bold=True)
        lx += w_t + 36
    draw_text(ctx, f"t = {run.time_s[fi]:4.2f}s / {t_max:4.2f}s", gx + gw, gy + gh + 17, 11.5, C_TEXT_LO, align="right")

    # Right bottom panel: Key Takeaways
    kx, ky, kw, kh = gx + gw + 22, gy, W - (gx + gw + 22) - 16, gh
    draw_panel(ctx, kx, ky, kw, kh, bg=C_PANEL, border_alpha=0.40, left_accent=C_AMBER)
    draw_text(ctx, "KEY MECHANIC TAKEAWAYS", kx + 16, ky + 24, 13.5, C_AMBER, bold=True)
    ty_k = ky + 52
    for line in ch["takeaways"]:
        draw_text(ctx, "▸", kx + 16, ty_k, 13.0, C_BLUE, bold=True)
        draw_text(ctx, line, kx + 32, ty_k, 13.0, C_TEXT_HI)
        ty_k += 28

    # Composite premultiplied BGRA Cairo overlay onto RGB canvas
    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    alpha = buf[:, :, 3:4].astype(np.float32) / 255.0
    ov_rgb = buf[:, :, 2::-1].astype(np.float32)
    return np.clip(ov_rgb + canvas_rgb.astype(np.float32) * (1.0 - alpha), 0, 255).astype(np.uint8)


# ---------------------------------------------------------------------------
# Full-Screen Explainer / Cheat-Sheet Cards (1920x1080)
# ---------------------------------------------------------------------------
def draw_intro_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 44, W - 96, H - 88, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_BLUE)

    # Title block
    ctx.set_source_rgba(*C_BLUE, 1.0)
    ctx.rectangle(96, 108, 9, 108)
    ctx.fill()
    draw_text(ctx, "HOW PROJECT REALITY DEVIATION WORKS", 126, 158, 46, C_TEXT_HI, bold=True)
    draw_text(ctx, "LIVE RETAIL PRBF2.exe ENGINE TELEMETRY, 3D CONES, MIN-MAX MECHANICS & RANGE MASTERY", 126, 202, 20, C_BLUE, bold=True)

    # Formula Hero Box
    draw_panel(ctx, 96, 248, W - 192, 148, bg=C_PANEL, border_alpha=0.50, left_accent=C_CYAN)
    draw_text(ctx, "EXACT 30 Hz ENGINE FORMULA (SoldierDeviationComp::updateDeviation)", 124, 286, 16, C_TEXT_LO, bold=True)
    draw_text(ctx, "m_deviation = ( minDev + fireDev + speedDev + turnDev + miscDev ) × poseMod × zoomMod", 124, 332, 25, C_CYAN, bold=True)
    draw_text(ctx, "Bullet Spread (DeviationComp::postFire):  v_perp = 0.01 × m_deviation × N(0,1) × v_muzzle", 124, 372, 18.5, C_AMBER, bold=True)

    # 3 explanation columns
    cols = [
        ("WHAT 1.0 DEVIATION MEANS", C_BLUE, [
            "1.0 unit = 1% of muzzle velocity (1σ)",
            "Angle: 1σ = 0.573° (10 mrad)",
            "Scale: 1σ = 1.0 cm per meter of range",
            "2σ Cone = 86.5% of shots (2 cm/m)",
            "Example: dev 0.12 @ 40m -> 2σ = ±9.6 cm",
        ]),
        ("5 ADDITIVE ACCUMULATORS", C_ORANGE, [
            "BASE (minDev): weapon accuracy floor",
            "FIRE: +add per shot, FROZEN while firing",
            "MOVE: WASD input (NO sub while rising!)",
            "TURN: mouse delta - turnDevSub per tick",
            "MISC: Jump OR Prone = +10.56 (5.0s!)",
        ]),
        ("WHAT WE'RE TESTING LIVE", C_GREEN, [
            "1-Taps vs Rapid Spam vs 3-Rd Bursts",
            "Full Auto + 59x Turn Asymmetry (M240B)",
            "Hipfire vs ADS (M4A1, M92FS, Mossberg)",
            "Stance Switches, Movement & Prone Trap",
            "Undeployed vs Deployed M249 + Min-Max!",
        ]),
    ]
    cw = (W - 192 - 48) / 3.0
    for i, (hdr, accent, lines) in enumerate(cols):
        cx = 96 + i * (cw + 24)
        draw_panel(ctx, cx, 434, cw, 315, bg=C_PANEL, border_alpha=0.40, top_accent=accent)
        draw_text(ctx, hdr, cx + 22, 474, 17, accent, bold=True)
        ly = 516
        for l in lines:
            draw_text(ctx, "▸", cx + 22, ly, 15.5, accent, bold=True)
            draw_text(ctx, l, cx + 44, ly, 15.5, C_TEXT_HI)
            ly += 42

    draw_text(
        ctx,
        "100% REAL RETAIL PR:BF2 v1.9.0.1 PHYSICS  |  40m SHOOTING RANGE (test_bootcamp)  |  0ms LOCAL SERVER",
        W * 0.5, H - 76, 16, C_TEXT_MID, bold=True, align="center",
    )

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def draw_minmax_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 40, W - 96, H - 80, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_AMBER)
    draw_text(ctx, "OVERLOOKED & MIN-MAX DEVIATION MECHANICS", 92, 108, 40, C_AMBER, bold=True)
    draw_text(ctx, "VERIFIED DIRECTLY AGAINST OPENBF2 ENGINE SOURCE + LIVE RETAIL PRBF2.exe TELEMETRY", 92, 144, 17, C_TEXT_MID, bold=True)

    cards = [
        ("1. KNIFE / PISTOL PRONE-SWAP BYPASS", C_GREEN, [
            "Engine only updates deviation on the ACTIVE weapon.",
            "Swap to Knife/Pistol -> Prone -> draw Primary/Bipod:",
            "the +10.56 penalty hits the knife — Primary stays 0.000!",
            "Cuts prone setup from 5.0s down to ~2.2s draw time.",
        ]),
        ("2. PRONE -> CROUCH (Ctrl) ZERO-PENALTY GET-UP", C_CYAN, [
            "Pressing Prone (Z) to get up triggers wantsProne -> +10.56!",
            "Pressing Crouch (Ctrl) from Prone sets wantsProne = FALSE.",
            "Result: stand up via Ctrl with 0.000 miscDev penalty!",
            "Stand <-> Crouch ALSO has 0 penalty & instant -25% cone.",
        ]),
        ("3. TICK-1 FLASH-ADS (BEATS zoomDelay!)", C_BLUE, [
            "m_deviationComp->setZoom(1) applies on TICK 1 of RMB.",
            "0.30x (rifle) / 0.20x (sniper) activates 367-1467ms",
            "BEFORE the scope animation finishes! Flash-ADS wins CQB.",
            "Wait for optic center, NOT the full zoomDelay fade.",
        ]),
        ("4. AVOID DIAGONAL (W+A) & WALL-PUSHING", C_RED, [
            "speedDev reads RAW KEY INPUTS, not actual velocity!",
            "Holding W+A adds BOTH fwd + strafe (2.24x faster bloom!)",
            "and NEVER subtracts speedDevSub while a key is held.",
            "Use pure A/D strafe or 1-2 tick micro-steps (66ms reset).",
        ]),
        ("5. FREE TRACKING & 59x MG/SNIPER ASYMMETRY", C_PURPLE, [
            "Smooth mouse tracking below turnDevSub adds 0.000 turnDev!",
            "HIDDEN TWEAK: GPMG (M240B) pitchAdd 0.594 vs yaw 0.0101",
            "(59x WORSE vertically!). Snipers are 10x worse vertically.",
            "Pre-level elevation first -> horizontal sweep is FREE!",
        ]),
        ("6. SHOTGUN & PISTOL CLASS QUIRKS", C_ORANGE, [
            "Shotgun devModLie (1.17x) is WORSE than Crouch (1.00x)!",
            "Always crouch with shotguns; ADS tightens center by 3.3x.",
            "Pistols: 1 tick of WASD maxes speedDev (0.45),",
            "but standing still + ADS gives 4.76x shrink + 0.42s reset!",
        ]),
    ]

    cw = (W - 184 - 28) / 2.0
    ch_h = 258.0
    for idx, (hdr, col, lines) in enumerate(cards):
        r = idx // 2
        c = idx % 2
        x = 92 + c * (cw + 28)
        y = 178 + r * (ch_h + 22)
        draw_panel(ctx, x, y, cw, ch_h, bg=C_PANEL, border_alpha=0.42, left_accent=col)
        draw_text(ctx, hdr, x + 22, y + 38, 18.5, col, bold=True)
        ly = y + 76
        for ln in lines:
            draw_text(ctx, "▸", x + 22, ly, 15.0, col, bold=True)
            draw_text(ctx, ln, x + 42, ly, 15.0, C_TEXT_HI)
            ly += 40

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def draw_mastery_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 40, W - 96, H - 80, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_CYAN)
    draw_text(ctx, "MASTERING PR DEVIATION: RANGE PLAYBOOK & REFERENCE", 92, 106, 38, C_TEXT_HI, bold=True)
    draw_text(ctx, "HOW TO SHOOT CLOSE, MID & LONG RANGE  |  EXACT WEAPON CLASS NUMBERS", 92, 140, 17, C_CYAN, bold=True)

    # 3 Range Columns
    ranges = [
        ("CLOSE RANGE (0–25m)", C_RED, [
            "Flash-ADS (RMB): 0.30x on Tick 1!",
            "M4 hip 2σ @ 15m = ±11.7cm (on torso)",
            "Crouch-snap (-25%, 0 pen) — NEVER prone!",
            "2-3 rd bursts or short auto stay on body",
            "Pure A/D micro-strafe; avoid W+A panic",
        ]),
        ("MID RANGE (30–100m)", C_AMBER, [
            "STOP WASD completely before firing",
            "Crouch + ADS: M4 2σ @ 50m = ±8.7 cm",
            "Pace 1-taps ~0.75s (full fireDev reset)",
            "Or double-tap (Shot 1+2) then pause 1.0s",
            "Avoid full auto: decay freezes while held",
        ]),
        ("LONG RANGE (100–300m+)", C_GREEN, [
            "Prone + ADS: M4 2σ @ 200m = ±30.6 cm",
            "Use Knife-Prone Swap or deploy Bipod!",
            "Wait full 5.0s if you proned with rifle",
            "Track smoothly below turnDevSub (0 turn)",
            "Exit prone with Ctrl (0 pen), NOT Z!",
        ]),
    ]
    rw = (W - 184 - 40) / 3.0
    for i, (hdr, col, lines) in enumerate(ranges):
        rx = 92 + i * (rw + 20)
        draw_panel(ctx, rx, 172, rw, 270, bg=C_PANEL, border_alpha=0.42, top_accent=col)
        draw_text(ctx, hdr, rx + 20, 210, 19.5, col, bold=True)
        ly = 248
        for ln in lines:
            draw_text(ctx, "▸", rx + 20, ly, 15.0, col, bold=True)
            draw_text(ctx, ln, rx + 40, ly, 15.0, C_TEXT_HI)
            ly += 37

    # Bottom Weapon Reference Table
    tx, ty, tw, th = 92, 468, W - 184, 535
    draw_panel(ctx, tx, ty, tw, th, bg=C_PANEL, border_alpha=0.45, top_accent=C_BLUE)
    headers = ["WEAPON CLASS", "minDev", "ADS MOD", "FIRE +ADD / RESET", "STANCE (S/C/P)", "PRONE ADS 2σ @ 100m"]
    cols_x = [tx + 20, tx + 345, tx + 480, tx + 625, tx + 960, tx + 1275]
    ctx.set_source_rgba(*C_PANEL_DK, 0.95)
    ctx.rectangle(tx + 1, ty + 3, tw - 2, 44)
    ctx.fill()
    for cx_h, h_txt in zip(cols_x, headers):
        draw_text(ctx, h_txt, cx_h, ty + 31, 14.5, C_AMBER, bold=True)

    table_rows = [
        ("M4A1 Carbine (5.56)",      "0.255", "0.30x", "+0.484  (0.72s / 1.51s max)", "1.52 / 1.14 / 1.00", "±15.3 cm (laser)"),
        ("AK-74M / M16A4 (Std)",     "0.246", "0.30x", "+0.572  (0.85s / 1.57s max)", "1.52 / 1.14 / 1.00", "±14.8 cm"),
        ("G3A3 Battle Rifle (7.62)", "0.238", "0.30x", "+0.616  (0.92s / 1.57s max)", "1.52 / 1.14 / 1.00", "±14.3 cm (1-tap!)"),
        ("M249 SAW (Undeployed)",    "0.392", "0.30x", "+0.576  (0.86s / 1.67s max)", "1.64 / 1.29 / 1.00", "±23.5 cm (wide)"),
        ("M249 SAW (Bipod Dep!)",    "0.152", "0.30x", "+0.135  (0.15s / 0.67s max)", "1.79 / 1.26 / 1.00", "± 9.1 cm (BEAM!)"),
        ("M240B / PKM (GPMG)",       "0.120", "0.30x", "+0.180  (0.21s / 0.73s max)", "2.00 / 1.38 / 1.00", "± 7.2 cm (59x V-turn)"),
        ("M24 / M40A3 (Sniper)",     "0.040", "0.20x", "+1.200  (4.82s / 7.23s max)", "1.73 / 1.41 / 1.00", "± 1.6 cm (10x V-turn)"),
        ("Beretta M92FS (Pistol)",   "0.900", "0.21x", "+0.360  (0.42s / 0.42s max)", "1.22 / 1.06 / 1.00", "±37.8 cm (4.76x ADS)"),
        ("Mossberg 590 (Buckshot)",  "0.480", "0.30x", "+0.840  (+1.00 subProjDev)",  "1.50 / 1.00 / 1.17", "Crouch > Prone!"),
    ]
    ry = ty + 52
    for idx, rvals in enumerate(table_rows):
        if idx % 2 == 0:
            ctx.set_source_rgba(*C_PANEL_DK, 0.48)
            ctx.rectangle(tx + 2, ry, tw - 4, 48)
            ctx.fill()
        col_hi = C_CYAN if "Bipod" in rvals[0] or "Sniper" in rvals[0] else C_TEXT_HI
        draw_text(ctx, rvals[0], cols_x[0], ry + 31, 15.0, col_hi, bold=True)
        draw_text(ctx, rvals[1], cols_x[1], ry + 31, 15.0, C_TEXT_HI)
        draw_text(ctx, rvals[2], cols_x[2], ry + 31, 15.0, C_CYAN, bold=True)
        draw_text(ctx, rvals[3], cols_x[3], ry + 31, 14.5, C_ORANGE)
        draw_text(ctx, rvals[4], cols_x[4], ry + 31, 14.5, C_TEXT_MID)
        draw_text(ctx, rvals[5], cols_x[5], ry + 31, 15.0, C_GREEN if "BEAM" in rvals[5] or "laser" in rvals[5] or "1.6" in rvals[5] else C_TEXT_HI, bold=True)
        ry += 51

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1080p60 PR:BF2 Deviation Master Showcase Video")
    ap.add_argument("--in-root", type=Path, default=DEFAULT_IN_ROOT)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_MP4)
    ap.add_argument("--chapters", nargs="+", help="Optional subset of chapter scenario names")
    ap.add_argument("--preview-dir", type=Path, help="Optional directory to dump keyframe PNGs for visual QA")
    args = ap.parse_args()

    selected = [c for c in CHAPTERS if not args.chapters or c["name"] in args.chapters]
    if not selected:
        print("No matching chapters selected.", file=sys.stderr)
        return 2

    runs: dict[str, ScenarioRun] = {}
    for ch in selected:
        print(f"Loading {ch['name']}...", flush=True)
        runs[ch["name"]] = load_run(args.in_root, ch["name"])

    args.out.parent.mkdir(parents=True, exist_ok=True)
    if args.preview_dir:
        args.preview_dir.mkdir(parents=True, exist_ok=True)

    ffmpeg_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(FPS),
        "-i", "-",
        "-c:v", "h264_nvenc", "-preset", "p5", "-tune", "hq",
        "-rc", "vbr", "-cq", "18", "-b:v", "0",
        "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        str(args.out),
    ]
    proc = subprocess.Popen(ffmpeg_cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None
    canvas = np.zeros((H, W, 3), dtype=np.uint8)
    total_frames = 0

    def write_frame(img: np.ndarray, repeat: int = 1) -> None:
        nonlocal total_frames
        raw = img.tobytes()
        for _ in range(repeat):
            proc.stdin.write(raw)
            total_frames += 1

    # 1. Intro Formula Card (4.5s)
    intro = draw_intro_card()
    if args.preview_dir:
        Image.fromarray(intro).save(args.preview_dir / "00_intro.png")
    write_frame(intro, int(4.5 * FPS))

    # 2. All Live Chapters
    for idx_ch, ch in enumerate(selected, 1):
        run = runs[ch["name"]]
        n = len(run.frames)
        print(f"Rendering {ch['badge']} {ch['name']} ({n} frames, {len(run.shots)} shots)...", flush=True)
        mid_preview = min(n - 1, max(10, int(n * 0.55)))
        for fi in range(n):
            img = draw_live_frame(canvas, run, fi, ch, "1.0x REAL-TIME")
            write_frame(img, 1)
            if args.preview_dir and fi == mid_preview:
                Image.fromarray(img).save(args.preview_dir / f"{idx_ch:02d}_{ch['name']}.png")

        # Add crisp 0.5x slow-mo highlight replay on key moments for high-impact chapters!
        if ch["name"] == "ads_vs_hip":
            # Replay Tick-1 ADS snap (ticks 115..165) at 0.5x slow-mo
            f0 = int(np.searchsorted(run.rel_tick, 115))
            f1 = int(np.searchsorted(run.rel_tick, 165))
            for fi in range(max(0, f0), min(n, f1)):
                img = draw_live_frame(canvas, run, fi, ch, "0.5x TICK-1 ADS")
                write_frame(img, 2)
        elif ch["name"] == "m249_bipod":
            # Hold final frame briefly (0.8s) to appreciate deployed burst dispersion
            write_frame(draw_live_frame(canvas, run, n - 1, ch, "SUMMARY HOLD"), int(0.8 * FPS))

    # 3. Overlooked & Min-Max Cheat-Sheet Card (6.5s)
    mm_card = draw_minmax_card()
    if args.preview_dir:
        Image.fromarray(mm_card).save(args.preview_dir / "98_minmax.png")
    write_frame(mm_card, int(6.5 * FPS))

    # 4. Close / Mid / Long Range Mastery + Weapon Reference Table (7.5s)
    mastery_card = draw_mastery_card()
    if args.preview_dir:
        Image.fromarray(mastery_card).save(args.preview_dir / "99_mastery.png")
    write_frame(mastery_card, int(7.5 * FPS))

    proc.stdin.close()
    rc = proc.wait()
    if rc != 0:
        print(f"ffmpeg failed rc={rc}", file=sys.stderr)
        return rc
    sz_mb = args.out.stat().st_size / (1024 * 1024)
    print(f"Rendered master video: {args.out} ({total_frames / FPS:.1f}s, {sz_mb:.1f} MiB)", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
