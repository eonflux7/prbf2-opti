#!/usr/bin/env python3
"""1080p60 V2 master explainer video compositor for Project Reality: BF2 weapon deviation.

Reads native 1920x1080@60fps retail PRBF2.exe captures + frame-synced client
deviation_trace.csv, per-projectile deviation_shots.csv (DeviationComp::postFire),
and server-authoritative server_dev_trace.csv from bench/results/deviation_showcase_v2/,
rendering a crisp 1920x1080@60fps technical showcase with:
  - Always-on 4.0x Live Optical Reticle/Target Zoom Loupe cropped from native 1080p
  - 0.33x Slow-Motion 2.6x Zoom-In Highlights showing first-bullet accuracy, recoil
    kick vs deviation bloom, <=0.01f sniper laser cliff, and shotgun pellet immunity
  - Live Server-vs-Client DeviationOnSwitch red/cyan desync overlay
  - 9 live chapters + 4 verified engine/weapon/mastery infographic cards

Usage:
  python3 bench/render_deviation_showcase.py
  python3 bench/render_deviation_showcase.py --preview-dir /tmp/previews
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
DEFAULT_IN_ROOT = BENCH_DIR / "results" / "deviation_showcase_v2"
DEFAULT_OUT_MP4 = BENCH_DIR / "videos" / "prbf2_deviation_showcase_1080p60.mp4"

W, H = 1920, 1080
SRC_W, SRC_H = 1920, 1080
FPS = 60

# Layout geometry
TOP_H = 64
VID_W, VID_H = 1280, 720
VID_Y = TOP_H                   # 64 .. 784
SIDE_X = VID_W                  # 1280 .. 1920 (640px wide)
SIDE_W = W - SIDE_X
BOT_Y = VID_Y + VID_H           # 784 .. 1080 (296px tall)
BOT_H = H - BOT_Y

# Flat PR Tactical Gunmetal + Blue Palette
C_BG       = (0.043, 0.055, 0.075)
C_PANEL    = (0.062, 0.079, 0.106)
C_PANEL_DK = (0.036, 0.047, 0.066)
C_LINE     = (0.420, 0.525, 0.650)
C_BLUE     = (0.255, 0.655, 0.985)
C_CYAN     = (0.180, 0.910, 0.870)
C_AMBER    = (0.955, 0.745, 0.285)
C_ORANGE   = (0.970, 0.520, 0.240)
C_RED      = (0.945, 0.340, 0.315)
C_MAGENTA  = (0.980, 0.300, 0.550)
C_GREEN    = (0.290, 0.905, 0.545)
C_PURPLE   = (0.720, 0.490, 0.960)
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
    proj_idx: int
    dummy_proj: int
    dev_at_shot: float
    fire_dev_pre: float
    misc_dev: float
    dev_right_cm40: float
    dev_up_cm40: float
    total_right_cm40: float
    total_up_cm40: float
    pose: int
    zoomed: int


@dataclass
class ScenarioRun:
    name: str
    mp4_path: Path
    src_w: int
    src_h: int
    n_frames: int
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
    aim_sx: np.ndarray
    aim_sy: np.ndarray
    r1_px: np.ndarray
    r2_px: np.ndarray
    tgt_sx: np.ndarray
    tgt_sy: np.ndarray
    srv_dev: np.ndarray | None
    srv_misc: np.ndarray | None
    shots: list[ShotRecord]


def probe_video_info(mp4_path: Path) -> tuple[int, int, int]:
    """Probe (width, height, frame_count) with ffprobe without decoding into RAM."""
    out = subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=width,height,nb_frames",
        "-of", "csv=p=0:s=,",
        str(mp4_path),
    ], text=True).strip()
    parts = out.split(",")
    sw, sh = int(parts[0]), int(parts[1])
    nb = int(parts[2]) if len(parts) >= 3 and parts[2].isdigit() else 10**9
    return sw, sh, nb


def iter_video_frames(
    mp4_path: Path,
    sw: int,
    sh: int,
    *,
    frame_range: tuple[int, int] | None = None,
):
    """Stream RGB24 frames one at a time from ffmpeg (O(1) RAM: ~6.2 MiB/frame)."""
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-i", str(mp4_path)]
    if frame_range is not None:
        f0, f1 = frame_range
        cmd += ["-vf", f"select=between(n\\,{f0}\\,{f1 - 1})", "-fps_mode", "passthrough"]
    cmd += ["-f", "rawvideo", "-pix_fmt", "rgb24", "-"]

    fb = sw * sh * 3
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    assert proc.stdout is not None
    try:
        while True:
            buf = proc.stdout.read(fb)
            if len(buf) < fb:
                break
            yield np.frombuffer(buf, dtype=np.uint8).reshape((sh, sw, 3))
    finally:
        proc.stdout.close()
        if proc.poll() is None:
            proc.terminate()
        proc.wait()


def align_server_trace(
    name: str,
    time_s: np.ndarray,
    min_dev: np.ndarray,
    fire_dev: np.ndarray,
    misc_dev: np.ndarray,
    srv_csv: Path,
) -> tuple[np.ndarray | None, np.ndarray | None]:
    """Align PRBF2_w32ded server_dev_trace.csv wall-clock rows to client time_s."""
    if not srv_csv.is_file():
        return None, None
    rows = list(csv.DictReader(srv_csv.open("r", encoding="utf-8", newline="")))
    if len(rows) < 5:
        return None, None

    s_unix = np.array([float(r["unix_s"]) for r in rows], dtype=np.float64)
    s_dev = np.array([float(r["srv_dev"]) for r in rows], dtype=np.float64)
    s_misc = np.array([float(r["srv_misc"]) for r in rows], dtype=np.float64)
    s_fire = np.array([float(r["srv_fire"]) for r in rows], dtype=np.float64)
    s_wep = [r["weapon"].lower() for r in rows]
    s_ev = [r["event"] for r in rows]

    # Pick sharpest unambiguous shared anchor between client and server
    offset = None
    # Anchor 1 (switch_desync): knife switch (client min_dev drops to 0.0)
    if name == "switch_desync":
        c_kni = np.where(min_dev < 0.001)[0]
        s_kni = [i for i, w in enumerate(s_wep) if "knife" in w and s_ev[i] == "SWITCH"]
        if len(c_kni) > 0 and s_kni:
            offset = s_unix[s_kni[0]] - float(time_s[c_kni[0]])
    # Anchor 2: first fire_dev rising edge (>0.05)
    if offset is None:
        c_fi = np.where(fire_dev > 0.05)[0]
        s_fi = np.where(s_fire > 0.05)[0]
        if len(c_fi) > 0 and len(s_fi) > 0:
            offset = s_unix[s_fi[0]] - float(time_s[c_fi[0]])
    # Anchor 3: end-of-trace alignment fallback
    if offset is None:
        offset = s_unix[-1] - float(time_s[-1])

    s_rel = s_unix - offset
    # Keep monotonic increasing timestamps for clean step/linear lookup
    order = np.argsort(s_rel, kind="stable")
    s_rel = s_rel[order]
    s_dev = s_dev[order]
    s_misc = s_misc[order]

    # Step-hold lookup (exact server state at or just before each client frame)
    idx = np.clip(np.searchsorted(s_rel, time_s, side="right") - 1, 0, len(s_rel) - 1)
    return s_dev[idx].copy(), s_misc[idx].copy()


def load_run(in_root: Path, name: str) -> ScenarioRun:
    run_dir = in_root / name
    mp4 = in_root / f"{name}_raw.mp4"
    trace_p = run_dir / "deviation_trace.csv"
    shots_p = run_dir / "deviation_shots.csv"
    srv_p = run_dir / "server_dev_trace.csv"
    if not mp4.is_file() or not trace_p.is_file():
        raise FileNotFoundError(f"Missing capture artifacts for {name} in {in_root}")

    rows = list(csv.DictReader(trace_p.open("r", encoding="utf-8", newline="")))
    sw, sh, nb_vid = probe_video_info(mp4)
    n = min(len(rows), nb_vid)
    rows = rows[:n]

    shots: list[ShotRecord] = []
    if shots_p.is_file():
        for r in csv.DictReader(shots_p.open("r", encoding="utf-8", newline="")):
            shots.append(ShotRecord(
                seq=int(r["shot_seq"]),
                video_frame=int(r["video_frame"]),
                time_s=float(r["time_ms"]) * 0.001,
                rel_tick=int(r["rel_tick"]),
                phase_id=int(r["phase_id"]),
                proj_idx=int(r["proj_idx"]),
                dummy_proj=int(r["dummy_proj"]),
                dev_at_shot=float(r["dev_at_shot"]),
                fire_dev_pre=float(r["fire_dev_pre"]),
                misc_dev=float(r["misc_dev"]),
                dev_right_cm40=float(r["dev_only_right_cm40"]),
                dev_up_cm40=float(r["dev_only_up_cm40"]),
                total_right_cm40=float(r["total_right_cm40"]),
                total_up_cm40=float(r["total_up_cm40"]),
                pose=int(r["pose"]),
                zoomed=int(r["zoomed"]),
            ))

    def col_f(k: str, default: float = 0.0) -> np.ndarray:
        if rows and k in rows[0]:
            return np.array([float(r[k]) for r in rows], dtype=np.float64)
        return np.full(n, default, dtype=np.float64)

    def col_i(k: str) -> np.ndarray:
        return np.array([int(r[k]) for r in rows], dtype=np.int32)

    t_s = col_f("time_ms") * 0.001
    m_dev = col_f("min_dev")
    f_dev = col_f("fire_dev")
    ms_dev = col_f("misc_dev")
    srv_dev, srv_misc = align_server_trace(name, t_s, m_dev, f_dev, ms_dev, srv_p)

    return ScenarioRun(
        name=name,
        mp4_path=mp4,
        src_w=sw,
        src_h=sh,
        n_frames=n,
        time_s=t_s,
        rel_tick=col_i("rel_tick"),
        phase_id=col_i("phase_id"),
        deviation=col_f("deviation"),
        min_dev=m_dev,
        fire_dev=f_dev,
        speed_dev=col_f("speed_dev"),
        turn_dev=col_f("turn_dev"),
        misc_dev=ms_dev,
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
        aim_sx=col_f("aim_sx", sw * 0.5),
        aim_sy=col_f("aim_sy", sh * 0.5),
        r1_px=col_f("r1_px", 0.0),
        r2_px=col_f("r2_px", 0.0),
        tgt_sx=col_f("tgt_sx", sw * 0.5),
        tgt_sy=col_f("tgt_sy", sh * 0.5),
        srv_dev=srv_dev,
        srv_misc=srv_misc,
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
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.85 * alpha)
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
    border_alpha: float = 0.38,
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
    if 0.0 < dev <= 0.01:
        return C_GREEN
    if dev > 0.70:
        return C_RED
    if dev > 0.22:
        return C_AMBER
    return C_CYAN


def pose_name(p: int) -> str:
    return {0: "STAND", 1: "CROUCH", 2: "PRONE", 3: "SWIM"}.get(int(p), "STAND")


def crop_and_resize(frame: np.ndarray, cx: float, cy: float, crop_w: float, crop_h: float, out_w: int, out_h: int) -> np.ndarray:
    """Safely crop a centered rectangle from native 1080p frame and scale cleanly."""
    sh, sw = frame.shape[:2]
    cw = min(float(sw), max(32.0, crop_w))
    ch = min(float(sh), max(32.0, crop_h))
    x0 = int(round(cx - cw * 0.5))
    y0 = int(round(cy - ch * 0.5))
    x0 = max(0, min(sw - int(round(cw)), x0))
    y0 = max(0, min(sh - int(round(ch)), y0))
    x1 = min(sw, x0 + int(round(cw)))
    y1 = min(sh, y0 + int(round(ch)))
    sub = frame[y0:y1, x0:x1]
    return np.asarray(Image.fromarray(sub).resize((out_w, out_h), Image.BILINEAR))


# ---------------------------------------------------------------------------
# 9 Live Chapters + Slow-Mo Zoom Highlights
# ---------------------------------------------------------------------------
CHAPTERS: list[dict[str, Any]] = [
    {
        "name": "m4_cadence",
        "badge": "CH 1/9",
        "title": "FIRST-BULLET ACCURACY: 1-TAPS vs SPAM vs 3-RD BURSTS",
        "weapon": "M4A1 ACOG 4x  |  minDev 0.255  |  fireDev +0.484 / 0.72s reset  |  Shot #1 = 0 recoil!",
        "y_max": 0.90,
        "target_half_cm": 65.0,
        "loupe_crop_w": 220.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: PACED 1-TAPS (0.93s > 0.72s RESET -> 1ST-BULLET LASER!)", C_GREEN),
            2: ("PHASE 2: RAPID SPAM (0.20s -> STAIRCASES TO fireDevMax = 1.012!)", C_RED),
            3: ("PHASE 3: 3-RD BURSTS (900 RPM · ZERO DECAY MID-BURST!)", C_AMBER),
        },
        "events": [
            (30, "1-TAPS", C_GREEN),
            (160, "RAPID SPAM", C_RED),
            (260, "3-RD BURSTS", C_AMBER),
        ],
        "takeaways": [
            "Shot #1 launches BEFORE recoil with pre-shot dev (0.117)",
            "Paced 1-taps (>0.72s) fully drain fireDev -> 0.000",
            "Rapid spam & bursts FREEZE decay (if !firing)",
            "Shot #3 of a burst hits 5x wider than Shot #1",
            "Engine quirk: Burst Shot #2/#3 skip peak kick frame!",
        ],
        "slowmo": [
            (26, 72, 3, 2.5, "0.33x 1ST-BULLET ZOOM"),
            (256, 286, 3, 2.5, "0.33x BURST BLOOM + RECOIL"),
        ],
    },
    {
        "name": "m240b_gpmg",
        "badge": "CH 2/9",
        "title": "GPMG ADS BURSTS, FULL AUTO + 59x VERTICAL TURN TRAP",
        "weapon": "M240B ELCAN 7.62mm  |  600 RPM  |  pitchAdd 0.594 vs yawAdd 0.0101 (59x x 5x msm!)",
        "y_max": 1.80,
        "target_half_cm": 95.0,
        "loupe_crop_w": 240.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: CONTROLLED 600 RPM ADS BURSTS (0.21s FAST RESET!)", C_CYAN),
            2: ("PHASE 2: FULL-AUTO HOLD (ZERO DECAY WHILE HOLDING LMB!)", C_RED),
            3: ("PHASE 3: FAST HORIZONTAL SWEEP -> yawAdd=0.0101 (turnDev = 0.00!)", C_GREEN),
            4: ("PHASE 4: TINY VERTICAL NUDGE -> 59x pitchAdd x 5x mouseSpeedMod!!", C_PURPLE),
        },
        "events": [
            (58, "ADS BURSTS", C_CYAN),
            (192, "FULL AUTO", C_RED),
            (298, "HORIZ (0.00!)", C_GREEN),
            (360, "VERT (59x!)", C_PURPLE),
        ],
        "takeaways": [
            "GPMG fireDev resets in 0.21s (4x faster than rifles!)",
            "ADS recoil is 40x smaller (zMod 0.025) + goBackOnRecoil=1",
            "HIDDEN TRAP: pitchAdd is 59x yawAdd x 5x mouseSpeedMod!",
            "Pulling mouse DOWN to control GPMG recoil ruins accuracy!",
            "Pre-level elevation first -> horizontal sweep is FREE!",
        ],
        "slowmo": [
            (354, 392, 3, 2.2, "0.33x 59x VERT TURN TRAP"),
        ],
    },
    {
        "name": "ads_vs_hip",
        "badge": "CH 3/9",
        "title": "HIPFIRE vs ADS: TICK-1 CONE DROP vs zoomDelay FIRE GATE",
        "weapon": "M4A1 Aimpoint 1x  |  devModZoom = 0.30 (3.33x)  |  zoomDelay = 0.40s busy() gate",
        "y_max": 2.20,
        "target_half_cm": 95.0,
        "loupe_crop_w": 145.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: STANDING HIPFIRE (zoomMod = 1.00x · WIDE CONE)", C_RED),
            2: ("PHASE 2: RMB -> TICK-1 0.30x DROP, BUT busy() BLOCKS FIRE 0.40s!", C_CYAN),
        },
        "events": [
            (15, "HIPFIRE (1.0x)", C_RED),
            (136, "RMB 0.30x", C_CYAN),
            (149, "+13t SHOT", C_GREEN),
        ],
        "takeaways": [
            "ADS multiplies ENTIRE deviation sum by 0.30x (11.1x area!)",
            "setZoom(1) drops crosshair & dev on TICK +1 of RMB...",
            "MYTH BUSTED: DefaultZoomComp::busy() blocks firing for",
            "the full zoomDelay (0.40s AR / 1.50s Sniper & Deployed)!",
            "Spamming LMB on tick 137 fires on tick 149 (+13 ticks).",
        ],
        "slowmo": [
            (130, 158, 3, 3.2, "0.33x zoomDelay GATE"),
        ],
    },
    {
        "name": "stances_move",
        "badge": "CH 4/9",
        "title": "STANCES, A vs W+A DOUBLE BLOOM, TRACKING & PRONE->CTRL",
        "weapon": "M4A1 ACOG 4x  |  Stand 1.52x / Crouch 1.14x / Prone 1.00x  |  Prone->Ctrl = 0 PENALTY!",
        "y_max": 4.20,
        "target_half_cm": 110.0,
        "loupe_crop_w": 230.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: STANDING ADS (1.52x)", C_BLUE),
            2: ("PHASE 2: CROUCH (Ctrl) -> ZERO miscDev, INSTANT -25% CONE!", C_GREEN),
            3: ("PHASE 3: PURE STRAFE (A) vs DIAGONAL (W+A = 2.24x FASTER BLOOM!)", C_AMBER),
            4: ("PHASE 4: SMOOTH TRACKING (0.000 turnDev!) vs FAST FLICK", C_PURPLE),
            5: ("PHASE 5: PRONE TRAP (+10.56 = 5.00s!) -> SETTLED PRONE (1.00x)", C_RED),
            6: ("PHASE 6: PRONE -> CROUCH (Ctrl) = ZERO miscDev! vs JUMP (+10.56)", C_CYAN),
        },
        "events": [
            (56, "CROUCH (0!)", C_GREEN),
            (126, "A STRAFE", C_AMBER),
            (188, "W+A (2.2x!)", C_RED),
            (262, "FREE TRACK", C_PURPLE),
            (334, "PRONE (+10.56!)", C_RED),
            (536, "Ctrl UP (0!)", C_CYAN),
            (596, "JUMP!", C_RED),
        ],
        "takeaways": [
            "Crouch & Prone->Ctrl get-up add 0.000 miscDev (client+srv!)",
            "speedDev reads RAW WASD: W+A adds fwd+strafe (2.24x!)",
            "Smooth pan below turnDevSub adds 0.000 turnDev",
            "Prone (Z) or Jump (Space) slams +10.56 miscDev (5.00s!)",
            "Always exit Prone with Ctrl (Crouch), NEVER Z (Prone)!",
        ],
        "slowmo": [],
    },
    {
        "name": "sniper_m24",
        "badge": "CH 5/9",
        "title": "BOLT-ACTION SNIPER: THE <= 0.01f ZERO-DEVIATION CLIFF",
        "weapon": "M24 10x  |  minDev 0.040 · Z=0.20  |  Stand 0.0138 vs Prone 0.0080 -> LITERAL 0.00 deg!",
        "y_max": 2.20,
        "target_half_cm": 35.0,
        "loupe_crop_w": 200.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: STANDING ADS (0.0138 > 0.01 -> GAUSSIAN SPREAD ACTIVE)", C_AMBER),
            2: ("PHASE 2: CROUCHED ADS (0.0113 > 0.01 -> STILL HAS SPREAD!)", C_BLUE),
            3: ("PHASE 3: PRONE ADS (0.0080 <= 0.01f -> LITERAL 0.000 cm LASER!!)", C_GREEN),
            4: ("PHASE 4: 10x VERTICAL TURN ASYMMETRY (HORIZ FREE vs VERT SPIKE)", C_PURPLE),
        },
        "events": [
            (64, "STAND (0.0138)", C_AMBER),
            (224, "CROUCH (0.0113)", C_BLUE),
            (240, "PRONE (+6.0)", C_RED),
            (404, "0.0080 = 0.00cm!", C_GREEN),
            (494, "10x VERT TURN", C_PURPLE),
        ],
        "takeaways": [
            "Engine gate (DeviationComp.cpp:121): if (dev > 0.01f)",
            "Stand (0.0138) & Crouch (0.0113) BOTH apply Gaussian RNG",
            "Prone settled (0.0080 <= 0.01f) skips spread -> 0.00 cm!",
            "Applies to all modern bolt-actions (NOT Falklands L42A1!)",
            "Track horizontally: vertical turn is 10x (Alex 15x) worse!",
        ],
        "slowmo": [
            (395, 424, 3, 2.4, "0.33x 0.00cm LASER CLIFF"),
        ],
    },
    {
        "name": "m249_bipod",
        "badge": "CH 6/9",
        "title": "LMG FULL AUTO: UNDEPLOYED vs PRONE BIPOD DEPLOYED",
        "weapon": "M249 SAW ELCAN 900 RPM  |  Undep 0.75 vs Dep 0.23  |  NOTE: 3.20s Server Switch Window!",
        "y_max": 6.00,
        "target_half_cm": 90.0,
        "loupe_crop_w": 240.0,
        "show_server": True,
        "phase_labels": {
            1: ("PHASE 1: STANDING UNDEPLOYED 900 RPM AUTO (dev = 0.75!)", C_RED),
            2: ("PHASE 2: PRONE BIPOD DEPLOYED AUTO (dev = 0.23 · 3.3x TIGHTER!)", C_CYAN),
        },
        "events": [
            (35, "UNDEP AUTO (0.75)", C_RED),
            (95, "PRONE + SLOT 4", C_AMBER),
            (292, "DEPLOYED AUTO (0.23!)", C_CYAN),
        ],
        "takeaways": [
            "Deployed Bipod drops minDev 2.6x (0.392 -> 0.152)",
            "Deployed fireDevAdd is 4.3x smaller (0.135/rd, 0.15s rst!)",
            "Sustained 900 RPM full auto shrinks 3.3x (0.75 -> 0.23)",
            "WARNING: Slot 4 switch injects 5.0s server DeviationOnSwitch!",
            "Wait 3.20s after deploy animation for server hitreg to match!",
        ],
        "slowmo": [],
    },
    {
        "name": "switch_desync",
        "badge": "CH 7/9",
        "title": "HIDDEN SERVER-ONLY DeviationOnSwitch DESYNC (MP TRAP!)",
        "weapon": "realityutilities.pyc  |  Client Shows 0.000 While Dedicated Server Slaps 5.0s miscDev!",
        "y_max": 12.00,
        "target_half_cm": 115.0,
        "loupe_crop_w": 240.0,
        "show_server": True,
        "phase_labels": {
            1: ("MYTH BUSTED: KNIFE->PRONE->M4 -> CLIENT 0.000, SERVER = 10.56!!", C_RED),
            2: ("DRAWING M92FS PISTOL -> 3.80s OF HIDDEN SERVER BLOOM AFTER DRAW!!", C_MAGENTA),
        },
        "events": [
            (12, "KNIFE", C_TEXT_MID),
            (30, "PRONE", C_AMBER),
            (46, "M4: SRV=10.56!", C_RED),
            (152, "DESYNC SHOTS!", C_RED),
            (220, "M9: SRV=10.80!", C_MAGENTA),
        ],
        "takeaways": [
            "Dedicated servers run DeviationOnSwitch on EVERY swap!",
            "Server writes miscDev = MiscMax (10.56 AR / 10.80 Pistol)",
            "NOT replicated to client -> crosshair & tracers LIE (0.00)!",
            "Knife Prone-Swap RESTARTS the 5.0s server timer (MP TRAP!)",
            "Wait post-draw: Pistol 3.8s, Bipod 3.2s, Sniper 2.7s, AR 2.3s",
        ],
        "slowmo": [
            (145, 190, 2, 2.2, "0.5x RED=SERVER vs CYAN=CLIENT"),
        ],
    },
    {
        "name": "pistol_m9",
        "badge": "CH 8/9",
        "title": "SIDEARM: 4.76x ADS SHRINK + 1-TICK speedDev CLIFF",
        "weapon": "Beretta M92FS (All 13 Pistols Identical)  |  Z=0.21  |  1-Tick WASD = 1.19s MAX Bloom!",
        "y_max": 1.80,
        "target_half_cm": 110.0,
        "loupe_crop_w": 150.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: PISTOL HIPFIRE (dev = 1.10 · HUGE SPREAD!)", C_RED),
            2: ("PHASE 2: STILL ADS (0.21x = 4.76x SHRINK + 0.42s FAST RESET!)", C_CYAN),
            3: ("PHASE 3: 1 SINGLE TICK (33ms) OF 'A' PEGS speedDev = 0.45 FOR 1.19s!", C_AMBER),
        },
        "events": [
            (15, "HIP (1.10!)", C_RED),
            (80, "ADS (0.21x!)", C_CYAN),
            (216, "1-TICK 'A' (1.19s!)", C_AMBER),
        ],
        "takeaways": [
            "All 13 PR pistols share exact deviation (minDev 0.90)",
            "devModZoom 0.21 shrinks spread 4.76x + 0.42s fire reset",
            "HIDDEN CLIFF: speedDevAdd (0.45) == speedDevMax (0.45)!",
            "Even 1 single 33ms WASD tap imposes a 1.19s penalty!",
            "Plus 3.80s server DeviationOnSwitch after emergency draw!",
        ],
        "slowmo": [
            (210, 240, 2, 2.8, "0.5x 1-TICK WASD CLIFF"),
        ],
    },
    {
        "name": "shotgun_m590",
        "badge": "CH 9/9",
        "title": "SHOTGUN: SHIPPED subProjectileDev BUG (8/9 PELLETS IMMUNE!)",
        "weapon": "Mossberg 590 (9 Pellets)  |  Jump dev=16.6 ONLY Scatters Pellet #0 — Pellets #1-8 Ignore It!",
        "y_max": 4.00,
        "target_half_cm": 120.0,
        "loupe_crop_w": 280.0,
        "show_server": False,
        "phase_labels": {
            1: ("PHASE 1: HIPFIRE BUCKSHOT (BASE CONE + 9 PELLETS)", C_AMBER),
            2: ("PHASE 2: ADS BUCKSHOT (Pellet #0 Inherits Prev Blast's Ghost Offset!)", C_CYAN),
            3: ("PHASE 3: JUMP BUG! dev=16.6 -> Pellet #0 (+8.6m!), Pellets #1-8 ON CHEST!!", C_MAGENTA),
        },
        "events": [
            (15, "HIP BUCK", C_AMBER),
            (88, "ADS BUCK", C_CYAN),
            (206, "JUMP (misc=14.4!)", C_RED),
            (246, "P0 +8.6m / P1-8 HIT!", C_MAGENTA),
        ],
        "takeaways": [
            "SHIPPED BUG (DeviationComp.cpp:96): dummy pellets 1..8",
            "NEVER read m_deviation! Always centered (subProjDev=1.0)!",
            "Post-jump blast (dev 16.6): Pellet #0 flew +8.6m off-target,",
            "while 8/9 pellets STILL hammered the 40m silhouette chest!",
            "Bonus: Shotgun Crouch (1.00x) beats Prone (1.17x)! Slugs unaffected.",
        ],
        "slowmo": [
            (236, 266, 3, 2.4, "0.33x 8/9 PELLETS IMMUNE!"),
        ],
    },
]


# ---------------------------------------------------------------------------
# Sidebar Target Silhouette & Live Frame Renderer
# ---------------------------------------------------------------------------
def draw_human_silhouette_40m(
    ctx: cairo.Context,
    cx: float,
    cy: float,
    px_per_cm: float,
) -> None:
    ctx.save()
    ctx.set_source_rgba(0.24, 0.31, 0.40, 0.46)
    ctx.arc(cx, cy - 42.0 * px_per_cm, 10.5 * px_per_cm, 0, 2 * math.pi)
    ctx.fill()
    ctx.rectangle(cx - 5.5 * px_per_cm, cy - 33.0 * px_per_cm, 11.0 * px_per_cm, 8.0 * px_per_cm)
    ctx.fill()
    ctx.rectangle(cx - 22.0 * px_per_cm, cy - 26.0 * px_per_cm, 44.0 * px_per_cm, 52.0 * px_per_cm)
    ctx.fill()
    ctx.rectangle(cx - 17.0 * px_per_cm, cy + 26.0 * px_per_cm, 34.0 * px_per_cm, 24.0 * px_per_cm)
    ctx.fill()

    ctx.set_source_rgba(0.58, 0.72, 0.86, 0.60)
    ctx.set_line_width(1.2)
    ctx.arc(cx, cy - 42.0 * px_per_cm, 10.5 * px_per_cm, 0, 2 * math.pi)
    ctx.stroke()
    ctx.rectangle(cx - 22.0 * px_per_cm, cy - 26.0 * px_per_cm, 44.0 * px_per_cm, 52.0 * px_per_cm)
    ctx.stroke()
    ctx.restore()


def render_static_bottom(run: ScenarioRun, ch: dict[str, Any]) -> cairo.ImageSurface:
    """Pre-render the static bottom timeline + takeaways panel once per chapter."""
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, BOT_H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)

    show_srv = bool(ch.get("show_server", False)) and (run.srv_dev is not None)
    ctx.rectangle(0, 0, W, BOT_H)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.55)
    ctx.set_line_width(1.5)
    ctx.move_to(0, 0.5)
    ctx.line_to(W, 0.5)
    ctx.stroke()

    gx, gy, gw, gh = 72, 40, 1266, BOT_H - 64
    draw_panel(ctx, gx, gy, gw, gh, bg=C_PANEL_DK, border_alpha=0.45)
    tl_hdr = (
        "LIVE DEVIATION TIMELINE  —  WHITE = CLIENT  |  DASHED RED = HIDDEN SERVER (DeviationOnSwitch!)"
        if show_srv else
        "LIVE EFFECTIVE DEVIATION TIMELINE (m_deviation)  —  SHADED BY SOURCE + SHOT TICKS"
    )
    draw_text(ctx, tl_hdr, gx, 24, 12.8, C_RED if show_srv else C_TEXT_HI, bold=True)

    y_max = float(ch["y_max"])
    t_max = max(float(run.time_s[-1]), 1.0)
    tick_max = max(int(run.rel_tick[-1]), 1)

    step_y = 0.2 if y_max <= 1.0 else (0.5 if y_max <= 2.4 else (1.0 if y_max <= 6.5 else 2.0))
    yv = 0.0
    while yv <= y_max + 1e-4:
        yy = gy + gh - (yv / y_max) * gh
        ctx.set_source_rgba(*C_LINE, 0.20)
        ctx.set_line_width(1.0)
        ctx.move_to(gx, yy)
        ctx.line_to(gx + gw, yy)
        ctx.stroke()
        draw_text(ctx, f"{yv:4.1f}", gx - 10, yy + 4, 11.2, C_TEXT_LO, align="right")
        yv += step_y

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

    if show_srv and run.srv_dev is not None:
        ctx.save()
        ctx.rectangle(gx, gy, gw, gh)
        ctx.clip()
        ctx.set_source_rgba(*C_RED, 0.92)
        ctx.set_line_width(2.4)
        ctx.set_dash([8.0, 5.0])
        for i in range(0, n_pts, 2):
            yy = gy + gh - (min(float(run.srv_dev[i]), y_max) / y_max) * gh
            if i == 0:
                ctx.move_to(xs[i], yy)
            else:
                ctx.line_to(xs[i], yy)
        ctx.stroke()
        ctx.set_dash([])
        ctx.restore()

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

    for s in run.shots:
        sx = gx + (s.time_s / t_max) * gw
        scol = C_GREEN if (s.fire_dev_pre < 0.02 and s.misc_dev < 0.05 and s.dummy_proj == 0) else C_AMBER
        ctx.set_source_rgba(*scol, 0.80)
        ctx.set_line_width(1.3)
        ctx.move_to(sx, gy + 1)
        ctx.line_to(sx, gy + 11)
        ctx.stroke()

    last_ex = -999.0
    stagger = False
    for ev_tick, ev_lbl, ev_col in ch["events"]:
        ex = gx + (min(ev_tick, tick_max) / tick_max) * gw
        if ex - last_ex < 120.0:
            stagger = not stagger
        else:
            stagger = False
        last_ex = ex
        ctx.set_source_rgba(*ev_col, 0.48)
        ctx.set_line_width(1.0)
        ctx.set_dash([3.0, 3.0])
        ctx.move_to(ex, gy + 14)
        ctx.line_to(ex, gy + gh)
        ctx.stroke()
        ctx.set_dash([])
        draw_text(ctx, ev_lbl, ex + 4, gy + (40 if stagger else 26), 10.5, ev_col, bold=True, shadow=True)

    lx = gx
    legends = [("BASE", C_BLUE), ("FIRE", C_ORANGE), ("MOVE", C_GREEN), ("TURN", C_PURPLE), ("MISC", C_RED)]
    if show_srv:
        legends.append(("SERVER (REAL)", C_RED))
    for leg_txt, leg_col in legends:
        ctx.set_source_rgba(*leg_col, 0.92)
        ctx.rectangle(lx, gy + gh + 8, 12, 10)
        ctx.fill()
        w_t = draw_text(ctx, leg_txt, lx + 17, gy + gh + 17, 10.8, C_TEXT_MID, bold=True)
        lx += w_t + 30

    kx, ky, kw, kh = gx + gw + 22, gy, W - (gx + gw + 22) - 16, gh
    draw_panel(ctx, kx, ky, kw, kh, bg=C_PANEL, border_alpha=0.40, left_accent=C_AMBER)
    draw_text(ctx, "KEY MECHANIC TAKEAWAYS", kx + 16, ky + 24, 13.0, C_AMBER, bold=True)
    ty_k = ky + 50
    for line in ch["takeaways"]:
        draw_text(ctx, "▸", kx + 14, ty_k, 12.2, C_BLUE, bold=True)
        draw_text(ctx, line, kx + 29, ty_k, 12.2, C_TEXT_HI)
        ty_k += 28
    return surf


def draw_live_frame(
    canvas_rgb: np.ndarray,
    raw_frame: np.ndarray,
    run: ScenarioRun,
    fi: int,
    ch: dict[str, Any],
    speed_label: str,
    *,
    main_zoom: float = 1.0,
    static_bot: cairo.ImageSurface | None = None,
) -> np.ndarray:
    canvas_rgb[:, :, :] = (11, 14, 19)
    sh, sw = raw_frame.shape[:2]

    aim_sx = float(run.aim_sx[fi])
    aim_sy = float(run.aim_sy[fi])
    tgt_sx = float(run.tgt_sx[fi])
    tgt_sy = float(run.tgt_sy[fi])
    r1_src_px = float(run.r1_px[fi])
    r2_src_px = float(run.r2_px[fi])

    # Center zoom smoothly on target chest if aim is reasonably close, else follow aim center
    dist_tgt_aim = math.hypot(tgt_sx - aim_sx, tgt_sy - aim_sy)
    focus_x = tgt_sx if dist_tgt_aim < 260.0 else aim_sx
    focus_y = tgt_sy if dist_tgt_aim < 260.0 else aim_sy

    # 1. Blit Main Viewport (1280x720) — either full 1080p supersampled or 2.2-2.6x Slow-Mo Zoom!
    if main_zoom > 1.05:
        crop_w = sw / main_zoom
        crop_h = sh / main_zoom
        canvas_rgb[VID_Y:VID_Y + VID_H, 0:VID_W] = crop_and_resize(raw_frame, focus_x, focus_y, crop_w, crop_h, VID_W, VID_H)
    elif sw == VID_W and sh == VID_H:
        canvas_rgb[VID_Y:VID_Y + VID_H, 0:VID_W] = raw_frame
    else:
        canvas_rgb[VID_Y:VID_Y + VID_H, 0:VID_W] = np.asarray(
            Image.fromarray(raw_frame).resize((VID_W, VID_H), Image.BILINEAR)
        )

    # 2. Blit Live 4.0x Optical Reticle/Target Zoom Loupe into Bottom-Left of Right Panel!
    lx_box, ly_box, lw_box, lh_box = SIDE_X + 14, VID_Y + 298, 302, 412
    l_img_x, l_img_y, l_img_w, l_img_h = lx_box + 8, ly_box + 32, lw_box - 16, lh_box - 82  # 286 x 330
    loupe_crop_w = float(ch.get("loupe_crop_w", 240.0))
    loupe_crop_h = loupe_crop_w * (l_img_h / l_img_w)
    loupe_cx = aim_sx if dist_tgt_aim > 160.0 else (0.65 * tgt_sx + 0.35 * aim_sx)
    loupe_cy = aim_sy if dist_tgt_aim > 160.0 else (0.65 * tgt_sy + 0.35 * aim_sy)
    # Clamp loupe center so we know exact pixel mapping from source 1080p -> loupe box
    lcw_i = min(sw, max(32, int(round(loupe_crop_w))))
    lch_i = min(sh, max(32, int(round(loupe_crop_h))))
    lx0 = max(0, min(sw - lcw_i, int(round(loupe_cx - lcw_i * 0.5))))
    ly0 = max(0, min(sh - lch_i, int(round(loupe_cy - lch_i * 0.5))))
    loupe_sub = raw_frame[ly0:ly0 + lch_i, lx0:lx0 + lcw_i]
    canvas_rgb[l_img_y:l_img_y + l_img_h, l_img_x:l_img_x + l_img_w] = np.asarray(
        Image.fromarray(loupe_sub).resize((l_img_w, l_img_h), Image.BILINEAR)
    )
    loupe_scale_x = l_img_w / float(lcw_i)
    loupe_scale_y = l_img_h / float(lch_i)

    # Start Cairo vector HUD overlay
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

    show_srv = bool(ch.get("show_server", False)) and (run.srv_dev is not None) and (run.srv_misc is not None)
    srv_d = float(run.srv_dev[fi]) if show_srv else dev
    srv_m = float(run.srv_misc[fi]) if show_srv else msc_d
    desync_active = show_srv and ((srv_m - msc_d) > 0.35) and (min_d > 0.001)

    # ------------------------------------------------------------------
    # 1. Top Header Bar (y = 0..TOP_H)
    # ------------------------------------------------------------------
    ctx.rectangle(0, 0, W, TOP_H)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.fill()
    ctx.rectangle(0, 0, W, 3.0)
    ctx.set_source_rgba(*(C_RED if desync_active else C_BLUE), 0.95)
    ctx.fill()
    ctx.set_source_rgba(*C_LINE, 0.45)
    ctx.set_line_width(1.2)
    ctx.move_to(0, TOP_H - 0.5)
    ctx.line_to(W, TOP_H - 0.5)
    ctx.stroke()

    draw_panel(ctx, 16, 12, 92, 40, bg=C_PANEL, border_alpha=0.5, left_accent=C_BLUE)
    draw_text(ctx, ch["badge"], 64, 38, 17, C_BLUE, bold=True, align="center")
    draw_text(ctx, ch["title"], 124, 32, 20.5, C_TEXT_HI, bold=True)
    draw_text(ctx, ch["weapon"], 124, 53, 12.8, C_TEXT_MID)

    def draw_pill(px: float, pw: float, label: str, val: str, accent: tuple[float, float, float]) -> None:
        draw_panel(ctx, px, 11, pw, 42, bg=C_PANEL, border_alpha=0.45, top_accent=accent)
        draw_text(ctx, label, px + 10, 26, 10.2, C_TEXT_LO, bold=True)
        draw_text(ctx, val, px + 10, 45, 14.0, accent, bold=True)

    p_col = C_GREEN if pose == 1 else (C_CYAN if pose == 2 else C_TEXT_HI)
    z_col = C_CYAN if zoomed else C_AMBER
    spd_col = C_MAGENTA if main_zoom > 1.05 else C_AMBER
    draw_pill(W - 588, 164, "STANCE", f"{pose_name(pose)} {p_mod:.2f}x", p_col)
    draw_pill(W - 414, 164, "OPTIC", f"{'ADS' if zoomed else 'HIP'} {z_mod:.2f}x", z_col)
    draw_pill(W - 240, 224, "PLAYBACK", speed_label, spd_col)

    # ------------------------------------------------------------------
    # 2A. Viewport Phase Banner + Slow-Mo Zoom Badge + Server Cone Overlay
    # ------------------------------------------------------------------
    ph_info = ch["phase_labels"].get(phase)
    if ph_info is not None:
        ph_txt, ph_col = ph_info
        ctx.select_font_face(FONT, cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
        ctx.set_font_size(15.0)
        tw = ctx.text_extents(ph_txt).width + 32
        draw_panel(ctx, 16, VID_Y + 14, min(tw, 860), 38, bg=C_PANEL_DK, bg_alpha=0.86, border_alpha=0.52, left_accent=ph_col)
        draw_text(ctx, ph_txt, 32, VID_Y + 38, 15.0, ph_col, bold=True, shadow=True)

    if main_zoom > 1.05:
        draw_panel(ctx, VID_W - 252, VID_Y + 14, 236, 36, bg=C_PANEL_DK, bg_alpha=0.88, border_alpha=0.65, left_accent=C_MAGENTA)
        draw_text(ctx, f"OPTICAL ZOOM {main_zoom:.1f}x", VID_W - 236, VID_Y + 37, 14.5, C_MAGENTA, bold=True, shadow=True)

    # Overlay HIDDEN RED SERVER CONE in main viewport when Server DeviationOnSwitch desync is active!
    if desync_active and r1_src_px > 0.2 and dev > 1e-4:
        srv_r1_src = r1_src_px * (srv_d / dev)
        ctx.save()
        ctx.rectangle(0, VID_Y, VID_W, VID_H)
        ctx.clip()
        if main_zoom > 1.05:
            mcw = sw / main_zoom
            mch = sh / main_zoom
            mx0 = max(0.0, min(sw - mcw, focus_x - mcw * 0.5))
            my0 = max(0.0, min(sh - mch, focus_y - mch * 0.5))
            vcx = (aim_sx - mx0) * (VID_W / mcw)
            vcy = VID_Y + (aim_sy - my0) * (VID_H / mch)
            vr1 = srv_r1_src * (VID_W / mcw)
        else:
            vcx = aim_sx * (VID_W / float(sw))
            vcy = VID_Y + aim_sy * (VID_H / float(sh))
            vr1 = srv_r1_src * (VID_W / float(sw))
        vr1_draw = min(vr1, 900.0)
        ctx.set_source_rgba(*C_RED, 0.14)
        ctx.arc(vcx, vcy, vr1_draw, 0, 2 * math.pi)
        ctx.fill()
        ctx.set_source_rgba(*C_RED, 0.92)
        ctx.set_line_width(3.0)
        ctx.set_dash([10.0, 6.0])
        ctx.arc(vcx, vcy, vr1_draw, 0, 2 * math.pi)
        ctx.stroke()
        ctx.set_dash([])
        draw_text(
            ctx,
            f"HIDDEN SERVER 1σ CONE (srv_dev = {srv_d:.2f} vs CLIENT {dev:.2f}!)",
            16, VID_Y + 72, 14.5, C_RED, bold=True, shadow=True,
        )
        ctx.restore()

    # Compact legend bottom-left of viewport
    leg_txt = (
        "CYAN DOTS: PELLETS #1-8 (IMMUNE!)   MAGENTA: PELLET #0 (AFFECTED!)"
        if run.name == "shotgun_m590" else
        "SOLID: 1σ (39%)   DASHED: 2σ (86.5%)   GREEN DOT: 1ST BULLET   AMBER: BLOOMED"
    )
    ctx.select_font_face(FONT, cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
    ctx.set_font_size(11.5)
    lw_leg = ctx.text_extents(leg_txt).width + 24
    draw_panel(ctx, 16, VID_Y + VID_H - 40, min(lw_leg, 650), 28, bg=C_PANEL_DK, bg_alpha=0.80, border_alpha=0.38)
    draw_text(ctx, leg_txt, 28, VID_Y + VID_H - 21, 11.5, C_TEXT_MID, bold=True)

    # ------------------------------------------------------------------
    # 2B. Right Sidebar: Formula Engine + 4.0x Live Zoom Loupe + 40m Target Plot
    # ------------------------------------------------------------------
    # Fill sidebar background OUTSIDE the loupe image rectangle so we don't erase the loupe!
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(SIDE_X, VID_Y, SIDE_W, l_img_y - VID_Y)
    ctx.fill()
    ctx.rectangle(SIDE_X, l_img_y + l_img_h, SIDE_W, BOT_Y - (l_img_y + l_img_h))
    ctx.fill()
    ctx.rectangle(SIDE_X, l_img_y, l_img_x - SIDE_X, l_img_h)
    ctx.fill()
    ctx.rectangle(l_img_x + l_img_w, l_img_y, W - (l_img_x + l_img_w), l_img_h)
    ctx.fill()

    ctx.set_source_rgba(*C_LINE, 0.55)
    ctx.set_line_width(1.5)
    ctx.move_to(SIDE_X + 0.5, VID_Y)
    ctx.line_to(SIDE_X + 0.5, BOT_Y)
    ctx.stroke()

    # Panel 1 (Top of Right Sidebar): Formula Engine (y = 74 .. 354, h = 280)
    fx, fy, fw, fh = SIDE_X + 14, VID_Y + 10, SIDE_W - 28, 280
    draw_panel(ctx, fx, fy, fw, fh, bg=C_PANEL, border_alpha=0.42, top_accent=C_RED if desync_active else heat_col)
    draw_text(ctx, "LIVE SOLDIERDEVIATIONCOMP ENGINE (30 Hz)", fx + 14, fy + 22, 13.0, C_TEXT_HI, bold=True)
    draw_text(ctx, "DEV = (min + fire + speed + turn + misc) × pose × zoom", fx + 14, fy + 40, 11.8, C_BLUE, bold=True)

    bars = [
        ("BASE  minDev", min_d, max(1.0, min_d * 1.2), C_BLUE, ""),
        ("FIRE  fireDev", fire_d, f_max, C_ORANGE, "FROZEN!" if firing else ""),
        ("MOVE  speedDev", spd_d, s_max, C_GREEN, ""),
        ("TURN  turnDev", trn_d, t_max_d, C_PURPLE, ""),
        ("MISC  miscDev", msc_d, m_max, C_RED,
         f"SRV {srv_m:4.1f}!" if desync_active else (f"{msc_d / (0.0704 * 30.0):.1f}s" if msc_d > 0.05 else "")),
    ]
    by = fy + 54
    bar_x = fx + 146
    bar_w = 278
    for lbl, val, vmax, col, extra in bars:
        draw_text(ctx, lbl, fx + 14, by + 13, 12.2, C_TEXT_MID, bold=True)
        ctx.rectangle(bar_x, by + 1, bar_w, 15)
        ctx.set_source_rgba(*C_PANEL_DK, 0.95)
        ctx.fill()
        # On switch_desync, draw a faint red ghost bar for hidden server miscDev!
        if lbl.startswith("MISC") and desync_active:
            s_frac = min(1.0, max(0.0, srv_m / max(vmax, 1e-4)))
            ctx.rectangle(bar_x, by + 1, bar_w * s_frac, 15)
            ctx.set_source_rgba(*C_RED, 0.45)
            ctx.fill()
        frac = min(1.0, max(0.0, val / max(vmax, 1e-4)))
        if frac > 0.002:
            ctx.rectangle(bar_x, by + 1, bar_w * frac, 15)
            ctx.set_source_rgba(*col, 0.92)
            ctx.fill()
        ctx.rectangle(bar_x + 0.5, by + 1.5, bar_w - 1.0, 14)
        ctx.set_source_rgba(*C_LINE, 0.35)
        ctx.set_line_width(1.0)
        ctx.stroke()
        draw_text(ctx, f"{val:5.3f}", bar_x + bar_w + 10, by + 13, 12.8, C_TEXT_HI if val > 0.001 else C_TEXT_LO, bold=True)
        if extra:
            draw_text(ctx, extra, fx + fw - 10, by + 13, 11.8, col, bold=True, align="right")
        by += 25

    ty = by + 6
    draw_panel(ctx, fx + 10, ty, fw - 20, 82, bg=C_PANEL_DK, border_alpha=0.45, left_accent=C_RED if desync_active else heat_col)
    rad2_40m_cm = dev * 2.0 * 40.2
    rad2_100m_cm = dev * 2.0 * 100.0
    deg_2sig = dev * 2.0 * 0.57296
    if desync_active:
        draw_text(ctx, "CLIENT (LIES!)   vs   SERVER (REAL!)", fx + 22, ty + 20, 11.2, C_RED, bold=True)
        draw_text(ctx, f"{dev:.3f}", fx + 22, ty + 54, 26.0, C_CYAN, bold=True)
        draw_text(ctx, f"SRV {srv_d:.2f}", fx + 150, ty + 54, 26.0, C_RED, bold=True)
        draw_text(ctx, f"SRV 2σ @40m: ±{srv_d * 2.0 * 40.2:5.0f}cm!", fx + 356, ty + 32, 12.8, C_RED, bold=True)
        draw_text(ctx, f"CLI 2σ @40m: ±{rad2_40m_cm:5.1f}cm", fx + 356, ty + 54, 12.5, C_CYAN, bold=True)
        draw_text(ctx, "DeviationOnSwitch DESYNC", fx + 356, ty + 73, 11.0, C_AMBER, bold=True)
    else:
        lbl_eff = "ZERO-DEV CLIFF (<=0.01f!)" if (0.0 < dev <= 0.01) else "EFFECTIVE m_deviation"
        draw_text(ctx, lbl_eff, fx + 22, ty + 20, 11.2, C_GREEN if (0.0 < dev <= 0.01) else C_TEXT_LO, bold=True)
        draw_text(ctx, f"{dev:.4f}", fx + 22, ty + 58, 29.0, heat_col, bold=True)
        if 0.0 < dev <= 0.01:
            draw_text(ctx, "SPREAD:  0.000° (SKIPPED!)", fx + 220, ty + 26, 13.5, C_GREEN, bold=True)
            draw_text(ctx, "@ 40m:   ± 0.0 cm (LASER!)", fx + 220, ty + 48, 13.5, C_GREEN, bold=True)
            draw_text(ctx, "@ 500m:  ± 0.0 cm (EXACT!)", fx + 220, ty + 70, 13.5, C_CYAN, bold=True)
        else:
            draw_text(ctx, f"2σ Cone:  ±{deg_2sig:4.2f}°", fx + 220, ty + 26, 13.0, C_TEXT_HI, bold=True)
            draw_text(ctx, f"@ 40m:    ±{rad2_40m_cm:5.1f} cm", fx + 220, ty + 48, 13.0, C_AMBER, bold=True)
            draw_text(ctx, f"@ 100m:   ±{rad2_100m_cm:5.0f} cm ({rad2_100m_cm/100.0:.2f}m)", fx + 220, ty + 70, 13.0, C_TEXT_MID, bold=True)

    # Panel 2 (Bottom-Left of Right Sidebar): LIVE OPTICAL ZOOM LOUPE FRAME + OVERLAY
    # Draw frame border & header/footer AROUND the blitted loupe pixels (do NOT fill over l_img!)
    ctx.set_source_rgba(*C_PANEL, 0.96)
    ctx.rectangle(lx_box, ly_box, lw_box, l_img_y - ly_box)
    ctx.fill()
    ctx.rectangle(lx_box, l_img_y + l_img_h, lw_box, (ly_box + lh_box) - (l_img_y + l_img_h))
    ctx.fill()
    ctx.rectangle(lx_box, l_img_y, l_img_x - lx_box, l_img_h)
    ctx.fill()
    ctx.rectangle(l_img_x + l_img_w, l_img_y, (lx_box + lw_box) - (l_img_x + l_img_w), l_img_h)
    ctx.fill()
    ctx.rectangle(lx_box + 0.5, ly_box + 0.5, lw_box - 1.0, lh_box - 1.0)
    ctx.set_source_rgba(*C_LINE, 0.42)
    ctx.set_line_width(1.0)
    ctx.stroke()
    ctx.rectangle(lx_box, ly_box, lw_box, 2.5)
    ctx.set_source_rgba(*(C_RED if desync_active else C_GREEN), 0.95)
    ctx.fill()
    draw_text(ctx, "LIVE RETICLE ZOOM LOUPE", lx_box + 10, ly_box + 22, 12.2, C_GREEN if not desync_active else C_RED, bold=True)

    # Crisp vector cone overlay inside the Loupe for sub-pixel accuracy on tiny ADS/sniper cones!
    ctx.save()
    ctx.rectangle(l_img_x, l_img_y, l_img_w, l_img_h)
    ctx.clip()
    laim_x = l_img_x + (aim_sx - lx0) * loupe_scale_x
    laim_y = l_img_y + (aim_sy - ly0) * loupe_scale_y
    lr1 = r1_src_px * loupe_scale_x
    lr2 = r2_src_px * loupe_scale_x
    if 0.0 < dev <= 0.01:
        # Bright emerald laser diamond + label
        ctx.set_source_rgba(0.02, 0.04, 0.06, 0.9)
        ctx.set_line_width(4.0)
        ctx.arc(laim_x, laim_y, 12.0, 0, 2 * math.pi)
        ctx.stroke()
        ctx.set_source_rgba(*C_GREEN, 1.0)
        ctx.set_line_width(2.0)
        ctx.arc(laim_x, laim_y, 12.0, 0, 2 * math.pi)
        ctx.stroke()
    elif lr1 > 0.5:
        # Crisp crisp vector 1-sigma & 2-sigma rings right on top of the zoomed 3D scene!
        if lr2 < 260.0:
            ctx.set_source_rgba(0.02, 0.04, 0.06, 0.80)
            ctx.set_line_width(3.4)
            ctx.set_dash([6.0, 4.0])
            ctx.arc(laim_x, laim_y, lr2, 0, 2 * math.pi)
            ctx.stroke()
            ctx.set_source_rgba(*heat_col, 0.92)
            ctx.set_line_width(1.6)
            ctx.arc(laim_x, laim_y, lr2, 0, 2 * math.pi)
            ctx.stroke()
            ctx.set_dash([])
        if lr1 < 260.0:
            ctx.set_source_rgba(0.02, 0.04, 0.06, 0.85)
            ctx.set_line_width(3.8)
            ctx.arc(laim_x, laim_y, lr1, 0, 2 * math.pi)
            ctx.stroke()
            ctx.set_source_rgba(*heat_col, 1.0)
            ctx.set_line_width(2.0)
            ctx.arc(laim_x, laim_y, lr1, 0, 2 * math.pi)
            ctx.stroke()
    if desync_active and lr1 > 0.2 and dev > 1e-4:
        slr1 = min(lr1 * (srv_d / dev), 250.0)
        ctx.set_source_rgba(*C_RED, 0.22)
        ctx.arc(laim_x, laim_y, slr1, 0, 2 * math.pi)
        ctx.fill()
        ctx.set_source_rgba(*C_RED, 0.95)
        ctx.set_line_width(2.5)
        ctx.set_dash([7.0, 4.0])
        ctx.arc(laim_x, laim_y, slr1, 0, 2 * math.pi)
        ctx.stroke()
        ctx.set_dash([])
    ctx.restore()

    ctx.rectangle(l_img_x + 0.5, l_img_y + 0.5, l_img_w - 1.0, l_img_h - 1.0)
    ctx.set_source_rgba(*C_LINE, 0.45)
    ctx.set_line_width(1.0)
    ctx.stroke()
    draw_text(ctx, f"1σ: {dev*40.2:4.1f}cm  2σ: {dev*80.4:4.1f}cm @40m", lx_box + 10, ly_box + lh_box - 28, 11.2, C_TEXT_HI, bold=True)
    draw_text(ctx, "Native 1080p crop · vector cones", lx_box + 10, ly_box + lh_box - 11, 10.2, C_TEXT_LO)

    # Panel 3 (Bottom-Right of Right Sidebar): 40m TRUE-SCALE HUMAN SILHOUETTE PLOT
    tx, ty2, tw2, th2 = lx_box + lw_box + 10, ly_box, (SIDE_X + SIDE_W - 14) - (lx_box + lw_box + 10), lh_box
    draw_panel(ctx, tx, ty2, tw2, th2, bg=C_PANEL, border_alpha=0.42, top_accent=C_CYAN)
    draw_text(ctx, "40m HUMAN TARGET PLOT", tx + 10, ty2 + 22, 12.2, C_CYAN, bold=True)

    p_x, p_y, p_w, p_h = tx + 10, ty2 + 32, tw2 - 20, 272
    half_cm = float(ch["target_half_cm"])
    plot_r_px = min(p_w, p_h) * 0.46
    tcx = p_x + p_w * 0.5
    tcy = p_y + p_h * 0.53
    px_per_cm = plot_r_px / half_cm

    ctx.save()
    ctx.rectangle(p_x, p_y, p_w, p_h)
    ctx.clip()
    ctx.set_source_rgba(*C_PANEL_DK, 0.98)
    ctx.rectangle(p_x, p_y, p_w, p_h)
    ctx.fill()

    for cm in (10, 25, 50, 75, 100):
        if half_cm > 50 and cm == 10:
            continue
        r_px = cm * px_per_cm
        if r_px > plot_r_px + 18:
            continue
        ctx.set_source_rgba(*C_LINE, 0.22)
        ctx.set_line_width(1.0)
        ctx.arc(tcx, tcy, r_px, 0, 2 * math.pi)
        ctx.stroke()
        draw_text(ctx, f"{cm}cm", tcx + 3, tcy - r_px + 10, 9.0, C_TEXT_LO)

    ctx.set_source_rgba(*C_LINE, 0.25)
    ctx.set_line_width(1.0)
    ctx.move_to(p_x, tcy)
    ctx.line_to(p_x + p_w, tcy)
    ctx.move_to(tcx, p_y)
    ctx.line_to(tcx, p_y + p_h)
    ctx.stroke()

    draw_human_silhouette_40m(ctx, tcx, tcy, px_per_cm)

    # Hidden server red cone on 40m plot if desyncing!
    if desync_active:
        sr1 = min((srv_d * 1.0 * 40.2) * px_per_cm, 260.0)
        ctx.set_source_rgba(*C_RED, 0.16)
        ctx.arc(tcx, tcy, sr1, 0, 2 * math.pi)
        ctx.fill()
        ctx.set_source_rgba(*C_RED, 0.92)
        ctx.set_line_width(2.0)
        ctx.set_dash([6.0, 4.0])
        ctx.arc(tcx, tcy, sr1, 0, 2 * math.pi)
        ctx.stroke()
        ctx.set_dash([])

    # Client 2-sigma & 1-sigma rings on 40m plot
    tr1_px = (dev * 1.0 * 40.2) * px_per_cm
    tr2_px = (dev * 2.0 * 40.2) * px_per_cm
    if 0.0 < dev <= 0.01:
        ctx.set_source_rgba(*C_GREEN, 1.0)
        ctx.set_line_width(2.0)
        ctx.arc(tcx, tcy, 5.5, 0, 2 * math.pi)
        ctx.stroke()
    else:
        if tr2_px >= 1.5:
            ctx.set_source_rgba(*heat_col, 0.14)
            ctx.arc(tcx, tcy, min(tr2_px, 260.0), 0, 2 * math.pi)
            ctx.fill()
            ctx.set_source_rgba(*heat_col, 0.85)
            ctx.set_line_width(1.6)
            ctx.set_dash([5.0, 3.5])
            ctx.arc(tcx, tcy, min(tr2_px, 260.0), 0, 2 * math.pi)
            ctx.stroke()
            ctx.set_dash([])
        if tr1_px >= 1.0:
            ctx.set_source_rgba(*heat_col, 0.98)
            ctx.set_line_width(1.7)
            ctx.arc(tcx, tcy, min(tr1_px, 260.0), 0, 2 * math.pi)
            ctx.stroke()

    phase_shots = [s for s in run.shots if s.phase_id == phase and s.video_frame <= fi]
    if not phase_shots:
        phase_shots = [s for s in run.shots if s.video_frame <= fi and (fi - s.video_frame) < 180]
    for s in phase_shots:
        sx = tcx + s.dev_right_cm40 * px_per_cm
        sy = tcy - s.dev_up_cm40 * px_per_cm
        # Clamp extreme outliers (+860cm shotgun P0!) to edge with arrow/marker
        clamped = False
        if abs(sx - tcx) > p_w * 0.47 or abs(sy - tcy) > p_h * 0.47:
            ang = math.atan2(sy - tcy, sx - tcx)
            sx = tcx + math.cos(ang) * (min(p_w, p_h) * 0.46)
            sy = tcy + math.sin(ang) * (min(p_w, p_h) * 0.46)
            clamped = True
        is_fresh = (fi - s.video_frame) < 10
        rad = 5.2 if (is_fresh or clamped) else 3.6
        if s.dummy_proj != 0:
            dot_col = C_CYAN
        elif s.fire_dev_pre < 0.02 and s.misc_dev < 0.05 and s.dev_at_shot <= 0.25:
            dot_col = C_GREEN
        elif s.misc_dev > 0.5:
            dot_col = C_MAGENTA
        else:
            dot_col = C_AMBER if is_fresh else C_ORANGE
        ctx.set_source_rgba(0.02, 0.03, 0.05, 0.95)
        ctx.arc(sx, sy, rad + 1.3, 0, 2 * math.pi)
        ctx.fill()
        ctx.set_source_rgba(*dot_col, 0.96)
        ctx.arc(sx, sy, rad, 0, 2 * math.pi)
        ctx.fill()
    ctx.restore()

    ctx.rectangle(p_x + 0.5, p_y + 0.5, p_w - 1.0, p_h - 1.0)
    ctx.set_source_rgba(*C_LINE, 0.42)
    ctx.set_line_width(1.0)
    ctx.stroke()

    # Compact 3-column stats strip under the 40m silhouette plot
    if phase_shots:
        rads = [math.hypot(s.dev_right_cm40, s.dev_up_cm40) for s in phase_shots]
        mean_r = float(np.mean(rads))
        hits = sum(
            1 for s in phase_shots
            if (abs(s.dev_right_cm40) <= 22.0 and -26.0 <= s.dev_up_cm40 <= 26.0)
            or (math.hypot(s.dev_right_cm40, s.dev_up_cm40 - 42.0) <= 10.5)
        )
        hit_pct = 100.0 * hits / len(phase_shots)
    else:
        mean_r, hit_pct = 0.0, 0.0

    sy_st = p_y + p_h + 20
    draw_text(ctx, "SHOTS", tx + 14, sy_st, 10.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{len(phase_shots)}", tx + 14, sy_st + 24, 20.0, C_TEXT_HI, bold=True)

    draw_text(ctx, "MEAN RAD", tx + 96, sy_st, 10.5, C_TEXT_LO, bold=True)
    draw_text(ctx, f"{mean_r:4.1f}cm" if phase_shots else "--", tx + 96, sy_st + 24, 18.0, C_AMBER, bold=True)

    draw_text(ctx, "TORSO HIT", tx + 202, sy_st, 10.5, C_TEXT_LO, bold=True)
    hcol = C_GREEN if hit_pct >= 80 else (C_AMBER if hit_pct >= 50 else C_RED)
    draw_text(ctx, f"{hit_pct:4.0f}%" if phase_shots else "--", tx + 202, sy_st + 24, 19.0, hcol, bold=True)

    draw_text(ctx, "44x52cm chest · 21cm head @40m", tx + 14, ty2 + th2 - 11, 10.2, C_TEXT_LO)

    # ------------------------------------------------------------------
    # 3. Bottom Strip: Cached Timeline + Dynamic Playhead (y = 784 .. 1080)
    # ------------------------------------------------------------------
    gx, gy, gw, gh = 72, BOT_Y + 40, 1266, BOT_H - 64
    t_max = max(float(run.time_s[-1]), 1.0)
    bot_surf = static_bot if static_bot is not None else render_static_bottom(run, ch)
    ctx.set_source_surface(bot_surf, 0, BOT_Y)
    ctx.paint()

    px_now = gx + (float(run.time_s[fi]) / t_max) * gw
    ctx.set_source_rgba(*C_CYAN, 0.95)
    ctx.set_line_width(2.0)
    ctx.move_to(px_now, gy)
    ctx.line_to(px_now, gy + gh)
    ctx.stroke()
    draw_text(ctx, f"t = {run.time_s[fi]:4.2f}s / {t_max:4.2f}s", gx + gw, gy + gh + 17, 11.2, C_TEXT_LO, align="right")

    # Fast integer premultiplied alpha composite (zero float32 full-screen allocations!)
    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    inv_a = (255 - buf[:, :, 3:4]).astype(np.uint16)
    ov_rgb = buf[:, :, 2::-1].astype(np.uint16)
    bg_term = (canvas_rgb.astype(np.uint16) * inv_a + 128) >> 8
    return np.minimum(255, ov_rgb + bg_term).astype(np.uint8)


# ---------------------------------------------------------------------------
# Full-Screen Explainer / Audit / Mastery Cards (1920x1080)
# ---------------------------------------------------------------------------
def draw_intro_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 44, W - 96, H - 88, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_BLUE)

    ctx.set_source_rgba(*C_BLUE, 1.0)
    ctx.rectangle(96, 104, 9, 108)
    ctx.fill()
    draw_text(ctx, "HOW PROJECT REALITY DEVIATION WORKS", 126, 154, 46, C_TEXT_HI, bold=True)
    draw_text(ctx, "NATIVE 1080p LIVE TELEMETRY, 518-WEAPON AUDIT, SERVER DESYNC, RECOIL & MASTERY", 126, 198, 19, C_BLUE, bold=True)

    draw_panel(ctx, 96, 244, W - 192, 152, bg=C_PANEL, border_alpha=0.50, left_accent=C_CYAN)
    draw_text(ctx, "EXACT 30 Hz ENGINE FORMULA (SoldierDeviationComp::updateDeviation)", 124, 280, 15.5, C_TEXT_LO, bold=True)
    draw_text(ctx, "m_deviation = ( minDev + fireDev + speedDev + turnDev + miscDev ) × poseMod × zoomMod", 124, 326, 25, C_CYAN, bold=True)
    draw_text(ctx, "DeviationComp::postFire:  if (dev > 0.01f)  v_perp = 0.01 × dev × N(0,1) × v_muzzle", 124, 368, 18.5, C_AMBER, bold=True)

    cols = [
        ("WHAT 1.0 DEVIATION MEANS", C_BLUE, [
            "1.0 unit = 1% muzzle velocity (1σ)",
            "Angle: 1σ = 0.573° (10 mrad)",
            "Linear: 1σ = 1.0 cm per meter",
            "2σ Cone = 86.5% of shots (2 cm/m)",
            "<= 0.01f: ZERO SPREAD (0.000°!)",
        ]),
        ("5 ACCUMULATORS + SERVER LAYER", C_ORANGE, [
            "FIRE: +add/shot, FROZEN while firing",
            "MOVE: raw WASD (W+A = 2.24x ramp!)",
            "TURN: pre-mouseSpeedMod (5x amp!)",
            "MISC: Jump OR Prone = +10.56 (5.0s)",
            "SERVER: DeviationOnSwitch on swaps!",
        ]),
        ("9 LIVE 1080p CHAPTERS + ZOOM", C_GREEN, [
            "M4A1 1st-Bullet, Spam & 3-Rd Bursts",
            "M240B ADS Auto + 59x Vert Turn Trap",
            "ADS Tick-1 vs zoomDelay + Stances",
            "M24 Sniper <=0.01f Laser + M249 Bipod",
            "Server Desync, M9 Cliff & Shotgun Bug",
        ]),
    ]
    cw = (W - 192 - 48) / 3.0
    for i, (hdr, accent, lines) in enumerate(cols):
        cx = 96 + i * (cw + 24)
        draw_panel(ctx, cx, 434, cw, 318, bg=C_PANEL, border_alpha=0.40, top_accent=accent)
        draw_text(ctx, hdr, cx + 22, 474, 16.5, accent, bold=True)
        ly = 516
        for l in lines:
            draw_text(ctx, "▸", cx + 22, ly, 15.2, accent, bold=True)
            draw_text(ctx, l, cx + 44, ly, 15.2, C_TEXT_HI)
            ly += 42

    draw_text(
        ctx,
        "100% REAL RETAIL PR:BF2 v1.9.0.1 CLIENT + DEDICATED SERVER  |  40.2m RANGE (test_bootcamp)",
        W * 0.5, H - 76, 15.5, C_TEXT_MID, bold=True, align="center",
    )
    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def draw_bugs_and_recoil_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 36, W - 96, H - 72, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_RED)
    draw_text(ctx, "ENGINE BUGS, SERVER DESYNC & RECOIL × DEVIATION", 92, 102, 38, C_RED, bold=True)
    draw_text(ctx, "VERIFIED IN OPENBF2 C++ SOURCE + PR realityutilities.pyc + LIVE RETAIL SERVER TELEMETRY", 92, 136, 16.5, C_TEXT_MID, bold=True)

    cards = [
        ("1. SERVER-ONLY DeviationOnSwitch DESYNC (MP!)", C_RED, [
            "Dedicated servers inject miscDev = MiscMax on EVERY swap!",
            "Client does NOT receive it -> crosshair & tracers LIE (0.00)!",
            "Hidden bloom AFTER draw: Pistol 3.8s, Bipod 3.2s, AR 2.35s.",
            "Knife Prone-Swap is an MP TRAP — restarts the 5.0s timer!",
        ]),
        ("2. PRONE -> CROUCH (Ctrl) ZERO-PENALTY GET-UP", C_CYAN, [
            "Standing up with Z (Prone) fires wantsProne -> +10.56 (5.0s).",
            "Pressing Ctrl (Crouch) from Prone sets wantsProne = FALSE!",
            "Zero weapon switch -> 0.000 miscDev on BOTH client & server!",
            "Stand <-> Crouch also has 0 penalty & instant -25% spread.",
        ]),
        ("3. SNIPER <= 0.01f ZERO-DEVIATION LASER CLIFF", C_GREEN, [
            "DeviationComp::postFire skips spread if m_deviation <= 0.01f!",
            "Modern Snipers: Stand 0.0138 / Crouch 0.0113 (Gaussian RNG)",
            "vs Prone ADS 0.0080 (Alex 0.0090) -> LITERAL 0.000° LASER!",
            "Exception: Falklands L42A1 (Z=0.30 -> 0.012) never hits 0°.",
        ]),
        ("4. SHIPPED BUCKSHOT BUG (8 OF 9 PELLETS IMMUNE)", C_MAGENTA, [
            "Pellets 1..8 (dummy=1) NEVER read m_deviation — fixed 1.0!",
            "Jumping (dev 16.6) throws Pellet #0 +8.6m; Pellets #1-8 hit!",
            "Pellet #0 inherits previous blast's last pellet ghost offset.",
            "All shotguns: Crouch (1.00x) beats Prone (1.17x)! Slugs unaffected.",
        ]),
        ("5. 59x VERTICAL TURN × 5x mouseSpeedMod (~295x!)", C_PURPLE, [
            "turnDev reads raw mouse BEFORE zoom.mouseSpeedMod (0.2)!",
            "GPMG vertical pitchAdd is 59x yawAdd -> 295x worse per deg!",
            "Snipers: 10x (Alex 15x) vertical; Deployed LMGs/DMRs: 4.5x.",
            "Ceiling-pinning bug: at turnMax, tiny jitter pins max forever!",
        ]),
        ("6. RECOIL × DEVIATION (MYTHS BUSTED)", C_AMBER, [
            "Recoil NEVER feeds into turnDev — ONLY your mouse pull does!",
            "Don't pull down on ADS GPMG (zMod=0.025) -> avoids 295x trap!",
            "Shipped Bug: goBackOnRecoil skips index 0 (largest recovery).",
            "Shipped Bug: Full-auto/burst Shot #2+ skips peak kick frame!",
        ]),
    ]

    cw = (W - 184 - 28) / 2.0
    ch_h = 262.0
    for idx, (hdr, col, lines) in enumerate(cards):
        r, c = idx // 2, idx % 2
        x = 92 + c * (cw + 28)
        y = 166 + r * (ch_h + 20)
        draw_panel(ctx, x, y, cw, ch_h, bg=C_PANEL, border_alpha=0.42, left_accent=col)
        draw_text(ctx, hdr, x + 20, y + 36, 17.5, col, bold=True)
        ly = y + 74
        for ln in lines:
            draw_text(ctx, "▸", x + 20, ly, 14.5, col, bold=True)
            draw_text(ctx, ln, x + 39, ly, 14.5, C_TEXT_HI)
            ly += 41

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def draw_roster_quirks_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 36, W - 96, H - 72, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_PURPLE)
    draw_text(ctx, "32-NATION / 518-WEAPON AUDIT: HIDDEN QUIRKS & OUTLIERS", 92, 102, 38, C_TEXT_HI, bold=True)
    draw_text(ctx, "RESOLVED ACROSS ALL 32 PR NATIONS & 105 ARCHETYPES IN objects_weapons_server.zip (LIVE-VERIFIED)", 92, 136, 15.5, C_PURPLE, bold=True)

    quirks = [
        ("SMGs vs CARBINES HIPFIRE MYTH", C_BLUE, "M4A1 standing hipfire (0.389) beats MP5A3 (0.480), MP7 (0.432) & AKS-74U (0.420)! PDWs also pay Z=0.50 in ADS (2x wider than M4A1)."),
        ("4.4x WW2 / LEGACY SMG RESET GAP", C_RED, "WW2GER MP40 (0.44s reset) beats PPSh-41, Thompson, M3, Sterling & MAT-49 (1.93s = 4.4x slower!). Live 1s taps: PPSh 2.58x wider!"),
        ("MG3 / LMG & SKS NATION SPLITS", C_ORANGE, "GER MG3 GPMG has FREE horiz sweep (0.000) vs MEC Support MG3 (max bloom!). RU/CH RPK/QBB beat M249 deployed (-10%). SKS reset = 2.35s!"),
        ("L128A1 SLUG ZERO-BLOOM LASER", C_GREEN, "UK Benelli M4 Slug: Stand ADS 0.108 (beats M4A1!), Crouch 0.072 < Prone 0.084 (+17% worse!), tiny fireDevMax 0.120 (0.56s reset)!"),
        ("PTRS-41 / PzB-39 PRONE-SHOTGUN BUG", C_MAGENTA, "WW2RU PTRS-41 & GER PzB-39 force onlyFireWhenProne=1 while using 'shotgun semiauto buck' -> locked at dev 0.168 (worst 1.17x stance)!"),
        ("DMR & SNIPER NATION ASYMMETRIES", C_AMBER, "FR HK417 (0.055) beats NL/GER HK417 (0.062) & GB L86/CH QBU-88 (0.035 dep). PL Alex (5.83s = 0s desync, 0.009 = 0°) vs GB82 L42A1 (0.012)!"),
        ("PISTOL 1-TICK CLIFF & FAST ADS", C_CYAN, "All 13 pistols peg speedMax (0.45) on 1 tick WASD (1.19s pen!). Browning HP (0.05s) & P38 (0.10s) ADS 2.5-5x faster than M92FS (0.25s)!"),
        ("AT / MANPADS & BULLPUP RECOIL BUG", C_PURPLE, "HAT hip == ADS (0.107); MANPADS prone 40x worse! RU AK-74M has lowest AR recoil (1.35-1.65); QBZ-95/FAMAS/TAR-21 irons pull RIGHT vs optics LEFT!"),
    ]

    qy = 170
    for hdr, col, desc in quirks:
        draw_panel(ctx, 92, qy, W - 184, 96, bg=C_PANEL, border_alpha=0.40, left_accent=col)
        draw_text(ctx, hdr, 118, qy + 34, 17.5, col, bold=True)
        draw_text(ctx, desc, 118, qy + 68, 14.5, C_TEXT_HI)
        qy += 106

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def draw_mastery_card() -> np.ndarray:
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.set_source_rgba(*C_BG, 1.0)
    ctx.rectangle(0, 0, W, H)
    ctx.fill()

    draw_panel(ctx, 48, 36, W - 96, H - 72, bg=C_PANEL_DK, border_alpha=0.35, top_accent=C_CYAN)
    draw_text(ctx, "MASTERING PR DEVIATION: RANGE PLAYBOOK & REFERENCE", 92, 100, 38, C_TEXT_HI, bold=True)
    draw_text(ctx, "SERVER-AUTHORITATIVE CLOSE / MID / LONG RANGE HABITS  |  10-CLASS WEAPON TABLE", 92, 134, 16.5, C_CYAN, bold=True)

    ranges = [
        ("CLOSE RANGE (0–25m)", C_RED, [
            "Keep primary out: swaps add 2.3-3.8s srv misc!",
            "Crouch-snap (Ctrl: -25%, 0 pen) — NEVER prone!",
            "Pure A/D micro-strafe; NEVER diagonal W+A (2.2x)",
            "Buckshot: 8/9 pellets ignore jump/move spread!",
            "M4 hip 2σ @15m = ±11.7cm (viable in rooms)",
        ]),
        ("MID RANGE (25–120m)", C_AMBER, [
            "Release WASD completely before firing",
            "Pistols: NEVER tap WASD (1 tick = 1.19s pen!)",
            "Crouch + ADS: M4 2σ @50m = ±8.7cm (1st bullet)",
            "Pace 1-taps: Carbine 0.72s / AR 0.85s / SKS 2.35s",
            "After hard flick, stop mouse 1 tick (unpins max)",
        ]),
        ("LONG RANGE (120m+)", C_GREEN, [
            "Go prone WITH primary out (no knife-swap trap!)",
            "Wait 5.0s prone settle (3.2s post-bipod switch)",
            "Snipers: go Prone -> 0.008 <= 0.01 = 0.00° laser!",
            "GPMG/Bipod: sweep horiz, hands OFF vertical pull!",
            "Exit prone with Ctrl (0 pen client+srv), NOT Z!",
        ]),
    ]
    rw = (W - 184 - 40) / 3.0
    for i, (hdr, col, lines) in enumerate(ranges):
        rx = 92 + i * (rw + 20)
        draw_panel(ctx, rx, 164, rw, 264, bg=C_PANEL, border_alpha=0.42, top_accent=col)
        draw_text(ctx, hdr, rx + 18, 200, 18.5, col, bold=True)
        ly = 236
        for ln in lines:
            draw_text(ctx, "▸", rx + 18, ly, 14.0, col, bold=True)
            draw_text(ctx, ln, rx + 36, ly, 14.0, C_TEXT_HI)
            ly += 37

    tx, ty, tw, th = 92, 448, W - 184, 562
    draw_panel(ctx, tx, ty, tw, th, bg=C_PANEL, border_alpha=0.45, top_accent=C_BLUE)
    headers = ["WEAPON CLASS", "minDev", "ADS", "FIRE RESET", "POST-DRAW SRV", "PRONE ADS 2σ @100m"]
    cols_x = [tx + 18, tx + 340, tx + 455, tx + 565, tx + 875, tx + 1190]
    ctx.set_source_rgba(*C_PANEL_DK, 0.95)
    ctx.rectangle(tx + 1, ty + 3, tw - 2, 42)
    ctx.fill()
    for cx_h, h_txt in zip(cols_x, headers):
        draw_text(ctx, h_txt, cx_h, ty + 29, 14.0, C_AMBER, bold=True)

    table_rows = [
        ("M4A1 / C8A3 Carbine",      "0.255", "0.30x", "+0.484 (0.72s / 1.51s max)", "2.35s desync", "±15.3 cm"),
        ("AK-74M / M16A4 / FAL",     "0.246", "0.30x", "+0.572 (0.85s / 1.57s max)", "2.10s desync", "±14.8 cm (FAL 14.3)"),
        ("MP5A3 vs Thompson SMG",    "0.360", "0.40x", "0.44s vs 1.93s (4.4x!)",     "2.30s desync", "±28.8 cm (PDW Z=0.5)"),
        ("SKS Semi-Auto Rifle",      "0.264", "0.30x", "+0.818 (2.35s bolt reset!)", "2.80s desync", "±15.8 cm (pace slow!)"),
        ("M249 SAW (Bipod Dep)",     "0.152", "0.30x", "+0.135 (0.15s / 0.67s max)", "3.20s desync", "± 9.1 cm (BEAM!)"),
        ("M240B / PKM / MG3 GPMG",   "0.120", "0.30x", "+0.180 (0.21s / 0.73s max)", "1.20s desync", "± 7.2 cm (295x V-turn)"),
        ("M14 EBR / SVD Deployed",   "0.055", "0.30x", "+0.616 (0.33s / 0.67s max)", "2.40s desync", "± 3.3 cm (Sup +50%!)"),
        ("M24 / M40A3 / L115A3",     "0.040", "0.20x", "+1.200 (4.82s / 7.23s max)", "2.70s desync", "± 0.0 cm (<=0.01f 0°!)"),
        ("Beretta M92FS (Pistols)",  "0.900", "0.21x", "+0.360 (0.42s · 1t WASD!)",  "3.80s desync", "±37.8 cm (4.76x ADS)"),
        ("Mossberg 590 / L128 Slug", "0.480", "0.30x", "8/9 buck immune · Slug 0.12", "2.30s desync", "Crouch > Prone!"),
    ]
    ry = ty + 48
    for idx, rvals in enumerate(table_rows):
        if idx % 2 == 0:
            ctx.set_source_rgba(*C_PANEL_DK, 0.48)
            ctx.rectangle(tx + 2, ry, tw - 4, 48)
            ctx.fill()
        col_hi = C_GREEN if "M24 /" in rvals[0] else (C_CYAN if "Bipod" in rvals[0] or "EBR" in rvals[0] else C_TEXT_HI)
        draw_text(ctx, rvals[0], cols_x[0], ry + 31, 14.5, col_hi, bold=True)
        draw_text(ctx, rvals[1], cols_x[1], ry + 31, 14.5, C_TEXT_HI)
        draw_text(ctx, rvals[2], cols_x[2], ry + 31, 14.5, C_CYAN, bold=True)
        draw_text(ctx, rvals[3], cols_x[3], ry + 31, 13.8, C_ORANGE)
        draw_text(ctx, rvals[4], cols_x[4], ry + 31, 13.8, C_RED if "3.8" in rvals[4] or "3.2" in rvals[4] else C_TEXT_MID, bold=("3.8" in rvals[4] or "3.2" in rvals[4]))
        draw_text(ctx, rvals[5], cols_x[5], ry + 31, 14.2, C_GREEN if "0.0 cm" in rvals[5] or "BEAM" in rvals[5] else C_TEXT_HI, bold=True)
        ry += 50.5

    buf = np.frombuffer(surf.get_data(), dtype=np.uint8).reshape((H, W, 4))
    return buf[:, :, 2::-1].copy()


def main() -> int:
    ap = argparse.ArgumentParser(description="Render 1080p60 V2 PR:BF2 Deviation Master Showcase Video")
    ap.add_argument("--in-root", type=Path, default=DEFAULT_IN_ROOT)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_MP4)
    ap.add_argument("--chapters", nargs="+", help="Optional subset of chapter scenario names")
    ap.add_argument("--preview-dir", type=Path, help="Optional directory to dump keyframe PNGs for visual QA")
    args = ap.parse_args()

    selected = [c for c in CHAPTERS if not args.chapters or c["name"] in args.chapters]
    if not selected:
        print("No matching chapters selected.", file=sys.stderr)
        return 2

    args.out.parent.mkdir(parents=True, exist_ok=True)
    if args.preview_dir:
        args.preview_dir.mkdir(parents=True, exist_ok=True)

    ffmpeg_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(FPS),
        "-i", "-",
        "-c:v", "h264_nvenc", "-preset", "p5", "-tune", "hq",
        "-rc", "vbr", "-cq", "17", "-b:v", "0",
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

    # 2. Stream ONE chapter at a time (O(1) RAM: ~6 MiB per frame, zero full-video buffering!)
    for idx_ch, ch in enumerate(selected, 1):
        run = load_run(args.in_root, ch["name"])
        n = run.n_frames
        print(f"Streaming {ch['badge']} {ch['name']} ({n} frames, {len(run.shots)} shots)...", flush=True)
        static_bot = render_static_bottom(run, ch)
        mid_preview = min(n - 1, max(10, int(n * 0.52)))
        for fi, raw_frame in enumerate(iter_video_frames(run.mp4_path, run.src_w, run.src_h)):
            if fi >= n:
                break
            img = draw_live_frame(canvas, raw_frame, run, fi, ch, "1.0x REAL-TIME", main_zoom=1.0, static_bot=static_bot)
            write_frame(img, 1)
            if args.preview_dir and fi == mid_preview:
                Image.fromarray(img).save(args.preview_dir / f"{idx_ch:02d}_{ch['name']}.png")

        # Stream dedicated zoomed slow-motion highlight clips (O(1) RAM!)
        for s_idx, (t0, t1, rep, zf, lbl) in enumerate(ch.get("slowmo", []), 1):
            f0 = int(np.searchsorted(run.rel_tick, t0))
            f1 = int(np.searchsorted(run.rel_tick, t1))
            f0 = max(0, min(n - 1, f0))
            f1 = max(f0 + 1, min(n, f1))
            sm_mid = (f0 + f1) // 2
            for off, raw_frame in enumerate(
                iter_video_frames(run.mp4_path, run.src_w, run.src_h, frame_range=(f0, f1))
            ):
                fi = f0 + off
                if fi >= f1:
                    break
                img = draw_live_frame(canvas, raw_frame, run, fi, ch, lbl, main_zoom=zf, static_bot=static_bot)
                write_frame(img, rep)
                if args.preview_dir and fi == sm_mid:
                    Image.fromarray(img).save(args.preview_dir / f"{idx_ch:02d}_{ch['name']}_slowmo{s_idx}.png")

    # 3. Closing Infographic Cards
    for tag, fn, dur in [
        ("97_bugs_recoil", draw_bugs_and_recoil_card, 7.0),
        ("98_roster_quirks", draw_roster_quirks_card, 6.5),
        ("99_mastery", draw_mastery_card, 7.5),
    ]:
        card = fn()
        if args.preview_dir:
            Image.fromarray(card).save(args.preview_dir / f"{tag}.png")
        write_frame(card, int(dur * FPS))

    proc.stdin.close()
    rc = proc.wait()
    if rc != 0:
        print(f"ffmpeg failed rc={rc}", file=sys.stderr)
        return rc
    sz_mb = args.out.stat().st_size / (1024 * 1024)
    print(f"Rendered master V2 video: {args.out} ({total_frames / FPS:.1f}s, {sz_mb:.1f} MiB)", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
