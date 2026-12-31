#!/usr/bin/env python3
"""Automated retail PR:BF2 live deviation showcase capture harness (1080p60 + server probe).

Spins up a disposable local headless PRBF2_w32ded.exe on UDP 16567 and connects a
retail PRBF2.exe client (zero added latency) on test_bootcamp's 40.2m shooting range.
Records native 1920x1080@60fps video with high-contrast 3D ImGui 1-sigma/2-sigma
deviation cones and bullet impact pips, plus frame-synced client deviation_trace.csv,
per-projectile deviation_shots.csv (DeviationComp::postFire), and server-authoritative
server_dev_trace.csv (capturing PR's server-only DeviationOnSwitch desync).

All staging is 100% non-destructive under bench/runtime_dev_{ded,cli}; never mutates
PRBENCH_PR_ROOT.

Usage:
  python3 bench/deviation_showcase.py --scenarios m4_cadence
  python3 bench/deviation_showcase.py --all
  python3 bench/deviation_showcase.py --list
"""

from __future__ import annotations

import argparse
import io
import os
import re
import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path
from typing import Any

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
sys.path.insert(0, str(BENCH_DIR))
import prbench  # noqa: E402

DED_DIR = BENCH_DIR / "runtime_dev_ded"
CLI_DIR = BENCH_DIR / "runtime_dev_cli"
HOOK_DLL = BENCH_DIR / "build" / "d3d9.dll"
OPTI_DLL = REPO_ROOT / "runtime" / "build" / "pr_opti.dll"
QOL_DLL = REPO_ROOT / "runtime" / "build" / "pr_qol.dll"

# test_bootcamp shooting range: 40.2m clear lane facing fixed target board at (-283.846, 26.05, 24.676)
DEFAULT_SPAWN_POS = (-324.0, 25.05, 24.7)
DEFAULT_SPAWN_ROT = (90.0, 0.0, 0.0)


def _build_scenarios() -> dict[str, dict[str, Any]]:
    """Tick-exact 30 Hz choreography scripts for each live weapon/mechanic chapter."""
    # Initial standing pitch; hook computes live 3D aim from g_cam.pos to the 40.2m target chest.
    P = 0.60
    return {
        "m4_cadence": {
            "title": "RIFLE CADENCE: 1-TAPS vs RAPID SPAM vs 3-RD BURSTS",
            "weapon": "M4A1 ACOG 4x (5.56mm Carbine · Single & 3-Rd Burst · 900 RPM)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,  # usa_rifleman -> usrif_m4scope
            "weapon_slot": 0,
            "draw_wait_ms": 3200,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 385,
            "script": [
                # Enter ADS cleanly (zoomDelay=0.40s = 12 ticks)
                "0 25 ads_on 0 0 1",
                "0 29 phase 1 0 1",
                # Phase 1: Paced 1-taps (~0.93s spacing > 0.72s fireDev reset) -> 1st-bullet accuracy!
                f"30 135 hold_aim 90.0 {P} 1",
                "30 135 tap 28 2 1",
                # Transition -> recenter & clear dots
                f"136 158 recenter 90.0 {P} 1",
                "156 156 clear_dots 0 0 2",
                # Phase 2: Rapid spam 1-taps (0.20s spacing -> staircases to fireDevMax=1.012!)
                f"160 226 hold_aim 90.0 {P} 2",
                "160 224 tap 6 2 2",
                # Transition -> recenter, switch to 3-round Burst, clear dots
                f"228 258 recenter 90.0 {P} 2",
                "236 236 firemode_toggle 0 0 3",
                "256 256 clear_dots 0 0 3",
                # Phase 3: 3-round bursts (900 RPM; zero decay during burst, Shot #2/#3 skip peak recoil!)
                f"260 368 hold_aim 90.0 {P} 3",
                "260 362 tap 38 4 3",
                f"369 385 recenter 90.0 {P} 3",
            ],
        },
        "m240b_gpmg": {
            "title": "GPMG ADS BURSTS, FULL AUTO + 59x VERTICAL TURN TRAP",
            "weapon": "M240B ELCAN 7.62mm (600 RPM · zMod=0.025 · pitchAdd 59x yawAdd!)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_mg", "pr_usa_soldier3"),
            "weapon_slot": 0,
            "draw_wait_ms": 4600,  # usmmg_m240belcan delayToUse = 3.80s!
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 430,
            "script": [
                # Enter ADS cleanly past delayToUse=3.8s (zoomDelay=1.50s = 45 ticks)
                "0 50 ads_on 0 0 1",
                "0 57 phase 1 0 1",
                # Phase 1: Controlled 3-4 rd ADS bursts (0.21s ultra-fast fireDev reset, tiny zMod=0.025 recoil!)
                "58 164 hold_aim 0 0 1",
                "58 160 tap 36 8 1",
                "165 188 recenter 0 0 1",
                "186 186 clear_dots 0 0 2",
                # Phase 2: Sustained ADS Full-Auto hold (zero fireDev decay while firing!)
                "192 252 hold_aim 0 0 2",
                "192 252 fire 0 0 2",
                "254 294 recenter 0 0 2",
                "292 292 clear_dots 0 0 3",
                # Phase 3: HIDDEN 59x ASYMMETRY IN ADS — Fast HORIZONTAL sweep (yawAdd=0.0101 -> 0.000!)
                "298 318 turn_rate 1.60 0.0 3",
                "319 339 turn_rate -1.60 0.0 3",
                "340 356 recenter 0 0 3",
                # Phase 4: Gentle VERTICAL pitch sweep in ADS (pitchAdd=0.594 x 5x mouseSpeedMod -> EXPLOSION!)
                "360 370 turn_rate 0.0 -0.45 4",
                "371 381 turn_rate 0.0 0.45 4",
                "382 430 recenter 0 0 4",
            ],
        },
        "ads_vs_hip": {
            "title": "HIPFIRE vs ADS: TICK-1 CONE DROP vs zoomDelay FIRE GATE",
            "weapon": "M4A1 Aimpoint 1x (devModZoom 0.30 · zoomDelay 0.40s busy() gate)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_rifleman_alt", "pr_usa_soldier1"),
            "weapon_slot": 0,
            "draw_wait_ms": 3200,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 305,
            "script": [
                "0 14 phase 1 0 1",
                # Phase 1: Standing Hipfire (zoomMod = 1.00x -> wide cone!)
                f"15 112 hold_aim 90.0 {P} 1",
                "15 110 tap 16 2 1",
                f"114 134 recenter 90.0 {P} 1",
                "134 134 clear_dots 0 0 2",
                # Phase 2: Press RMB at tick 136, spam LMB from 137 -> proves Tick-1 0.30x drop vs tick 149 (+12t) fire gate!
                "136 136 ads_toggle 0 0 2",
                f"137 282 hold_aim 90.0 {P} 2",
                "137 152 tap 2 1 2",
                "166 280 tap 20 2 2",
                "283 305 phase 2 0 2",
            ],
        },
        "stances_move": {
            "title": "STANCES, MOVEMENT (A vs W+A), TURNING & PRONE->CTRL",
            "weapon": "M4A1 ACOG 4x (Stand 1.52x · Crouch 1.14x · Prone 1.00x)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "weapon_slot": 0,
            "draw_wait_ms": 3200,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 640,
            "script": [
                "0 25 ads_on 0 0 1",
                "0 28 phase 1 0 1",
                # Phase 1: Standing ADS reference shot
                "30 31 fire 0 0 1",
                f"34 54 recenter 90.0 {P} 1",
                # Phase 2: Crouch hold -> ZERO miscDev, instant -25% cone!
                "56 108 crouch_hold 0 0 2",
                "58 70 recenter 0 0 2",
                "72 73 fire 0 0 2",
                "76 90 hold_aim 0 0 2",
                "94 95 fire 0 0 2",
                "110 124 recenter 0 0 2",
                "122 122 clear_dots 0 0 3",
                # Phase 3: Pure Strafe (A) vs Diagonal (W+A = 2.24x faster bloom!)
                "126 150 strafe -1.0 0 3",
                "151 186 recenter 0 0 3",
                "188 212 forward 1.0 0 3",
                "188 212 strafe 1.0 0 3",
                "213 260 recenter 0 0 3",
                # Phase 4: Free Below-Threshold Tracking (0.000!) vs Fast Flick
                "262 292 turn_rate 0.35 0.0 4",
                "293 301 turn_rate -0.90 0.0 4",
                "302 332 recenter 0 0 4",
                "330 330 clear_dots 0 0 5",
                # Phase 5: THE PRONE TRAP -> miscDev = +10.56 (5.00s full settle!)
                "334 334 prone_toggle 0 0 5",
                "342 360 recenter 0 0 5",
                # Impatient shot mid-settle while cone is blown out (aimed straight at target!)
                "364 365 fire 0 0 5",
                "372 480 recenter 0 0 5",
                # Wait full 5.0s -> settled Prone (1.00x) laser shots!
                "490 490 clear_dots 0 0 5",
                "494 495 fire 0 0 5",
                "498 518 hold_aim 0 0 5",
                "520 521 fire 0 0 5",
                # Phase 6: TRICK — Prone -> Crouch (Ctrl) = ZERO miscDev get-up! Then Jump (+10.56)
                "534 534 clear_dots 0 0 6",
                "536 576 crouch_hold 0 0 6",
                "540 556 recenter 0 0 6",
                "560 561 fire 0 0 6",
                "578 594 recenter 0 0 6",
                "596 596 jump 0 0 6",
                "598 640 phase 6 0 6",
            ],
        },
        "sniper_m24": {
            "title": "BOLT-ACTION SNIPER: THE <= 0.01f ZERO-DEVIATION CLIFF",
            "weapon": "M24 10x (minDev 0.040 · Z=0.20 · Stand 0.0138 vs Prone 0.0080 = 0.00 deg!)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_sniper", "pr_usa_soldier1"),
            "weapon_slot": 0,
            "draw_wait_ms": 3400,  # ussni_m24 delayToUse = 2.30s
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 540,
            "script": [
                # Enter 10x ADS cleanly (zoomDelay=1.50s = 45t)
                "0 50 ads_on 0 0 1",
                "0 55 phase 1 0 1",
                # Phase 1: Standing ADS (dev = 0.0138 > 0.01 -> Gaussian spread active!)
                "56 62 recenter 0 0 1",
                "64 65 fire 0 0 1",
                "70 74 phase 1 0 1",
                # Phase 2: Crouch hold + wait 150t (4.82s fireDev reset) -> Crouched ADS (0.0113 > 0.01!)
                "76 236 crouch_hold 0 0 2",
                "80 218 recenter 0 0 2",
                "224 225 fire 0 0 2",
                # Phase 3: Go Prone + wait 156t (5.00s miscDev + 4.82s fireDev drain together!) -> dev=0.0080 <= 0.01!
                "240 240 prone_toggle 0 0 3",
                "250 398 recenter 0 0 3",
                "396 396 clear_dots 0 0 3",
                # Settled Prone laser shot -> EXACT +0.00, +0.00 cm ZERO DEVIATION!!
                "404 405 fire 0 0 3",
                "406 438 recenter 0 0 3",
                # Phase 4: 10x Vertical Turn Asymmetry on Sniper (horiz free vs vert pitch explosion!)
                "442 460 turn_rate 0.60 0.0 4",
                "461 479 turn_rate -0.60 0.0 4",
                "480 492 recenter 0 0 4",
                "494 504 turn_rate 0.0 -0.55 4",
                "505 515 turn_rate 0.0 0.55 4",
                "516 540 recenter 0 0 4",
            ],
        },
        "m249_bipod": {
            "title": "LMG FULL AUTO: UNDEPLOYED vs PRONE BIPOD DEPLOYED",
            "weapon": "M249 SAW ELCAN 900 RPM (Undeployed 0.75 vs Deployed 0.23 + Server Switch!)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_support", "pr_usa_soldier3"),
            "weapon_slot": 0,
            "draw_wait_ms": 4000,  # uslmg_m249elcan delayToUse = 3.40s
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 445,
            "script": [
                "0 30 ads_on 0 0 1",
                "0 34 phase 1 0 1",
                # Phase 1: Standing Undeployed Full Auto (1.3s @ 900 RPM)
                f"35 74 hold_aim 90.0 {P} 1",
                "35 74 fire 0 0 1",
                f"76 92 recenter 90.0 {P} 1",
                "92 92 clear_dots 0 0 2",
                # Go prone + switch to slot 4 (Deployed Bipod -> server injects 5.0s DeviationOnSwitch!)
                "95 95 prone_toggle 0 0 2",
                "112 112 weapon 4 0 2",
                # Wait full 5.0s post-switch so BOTH client AND server are settled, recentering UP onto target chest!
                "145 280 recenter 0 0 2",
                "190 255 ads_on 0 0 2",
                "286 286 clear_dots 0 0 2",
                # Phase 2: Prone Bipod Deployed sustained Full Auto dead-center on silhouette chest!
                "292 368 hold_aim 0 0 2",
                "292 368 fire 0 0 2",
                "370 445 recenter 0 0 2",
            ],
        },
        "switch_desync": {
            "title": "HIDDEN SERVER-ONLY DeviationOnSwitch DESYNC (MP TRAP!)",
            "weapon": "M4A1 + Knife + M92FS — Client Shows 0.000 While Server Slaps Full 5.0s miscDev!",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_officer", "pr_usa_soldier6"),
            "weapon_slot": 0,
            "draw_wait_ms": 3400,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 395,
            "script": [
                # Phase 1: "Knife Prone-Swap" -> Knife (1) -> Prone -> M4A1 (3)
                # Client shows miscDev=0.000, Server injects srv_misc=10.56 (2.35s desync AFTER draw!)
                "0 10 phase 1 0 1",
                "12 12 weapon 1 0 1",
                "30 30 prone_toggle 0 0 1",
                "46 46 weapon 3 0 1",
                "118 148 recenter 0 0 1",
                "130 148 ads_on 0 0 1",
                # Fire 2 shots during the hidden 2.35s post-draw server desync window!
                "152 153 fire 0 0 1",
                "166 178 recenter 0 0 1",
                "182 183 fire 0 0 1",
                "188 214 recenter 0 0 1",
                # Phase 2: Switch to M92FS Pistol (slot 2) -> delayToUse=1.20s vs 5.00s = 3.80s HIDDEN SERVER DESYNC!
                "216 216 clear_dots 0 0 2",
                "220 220 weapon 2 0 2",
                "260 282 recenter 0 0 2",
                "266 288 ads_on 0 0 2",
                "292 360 hold_aim 0 0 2",
                "292 356 tap 20 2 2",
                "362 395 recenter 0 0 2",
            ],
        },
        "pistol_m9": {
            "title": "SIDEARM: 4.76x ADS SHRINK + 1-TICK speedDev CLIFF",
            "weapon": "Beretta M92FS (minDev 0.90 · Z=0.21 · 1-tick WASD = 1.19s MAX bloom!)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_officer", "pr_usa_soldier6"),
            "weapon_slot": 2,
            "draw_wait_ms": 5200,  # let 5.0s server switch penalty drain before Phase 1
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 300,
            "script": [
                "0 14 phase 1 0 1",
                # Phase 1: Hipfire (dev = 0.90 * 1.222 = 1.10!)
                f"15 72 hold_aim 90.0 {P} 1",
                "15 72 tap 14 2 1",
                f"74 96 recenter 90.0 {P} 1",
                "80 96 ads_on 0 0 2",
                "96 96 clear_dots 0 0 2",
                # Phase 2: Standing Still ADS (devModZoom 0.21 -> 4.76x tighter, 0.42s reset!)
                f"100 186 hold_aim 90.0 {P} 2",
                "100 180 tap 16 2 2",
                "188 206 recenter 0 0 2",
                # Phase 3: HIDDEN QUIRK — 1 SINGLE TICK (33ms) of A-strafe pegs speedDev=0.45 MAX for 1.19s!
                "212 212 clear_dots 0 0 3",
                "216 216 strafe -1.0 0 3",
                "218 222 recenter 0 0 3",
                "224 225 fire 0 0 3",
                "228 295 recenter 0 0 3",
            ],
        },
        "shotgun_m590": {
            "title": "SHOTGUN: SHIPPED subProjectileDev BUG (8/9 PELLETS IMMUNE!)",
            "weapon": "Mossberg 590 (9 Pellets · Jump miscDev=14.4 ONLY Hits Pellet #0!)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_specialist", "pr_usa_soldier4"),
            "weapon_slot": 4,
            "draw_wait_ms": 5200,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 310,
            "script": [
                "0 14 phase 1 0 1",
                # Phase 1: 2 Hipfire buckshot blasts
                f"15 76 hold_aim 90.0 {P} 1",
                "15 76 tap 32 2 1",
                f"78 106 recenter 90.0 {P} 1",
                "88 88 ads_toggle 0 0 2",
                "106 106 clear_dots 0 0 2",
                # Phase 2: 2 ADS buckshot blasts (Pellet #0 inherits ghost offset; Pellets #1-8 fixed sub=1.0!)
                f"114 184 hold_aim 90.0 {P} 2",
                "114 184 tap 36 2 2",
                "188 188 ads_toggle 0 0 3",  # back to hipfire for dramatic jump blowout!
                "196 202 recenter 0 0 3",
                "202 202 clear_dots 0 0 3",
                # Phase 3: JUMP BUG PROOF — Jump at tick 206 (miscDev=14.4!), fire on landing (dev ~ 18.5!)
                # Pellet #0 (magenta) flies meters off-target; Pellets #1-8 (cyan) STILL hammer the chest!
                "206 206 jump 0 0 3",
                "224 252 recenter 0 0 3",
                "230 248 tap 4 2 3",
                "254 310 recenter 0 0 3",
            ],
        },
    }


SCENARIOS = _build_scenarios()

_FACTION_SUFFIXES = (
    "_night_para_sp", "_night_para", "_night_sp", "_ziptie_sp_iron",
    "_ziptie_iron", "_ziptie_sp", "_sp_iron", "_para_sp",
    "_vehicles", "_ziptie", "_night", "_iron", "_para", "_sp",
)


def _base_faction_dir(tag: str) -> str:
    low = tag.lower()
    for suf in _FACTION_SUFFIXES:
        if low.endswith(suf):
            return low[: -len(suf)]
    return low


def load_faction_registry(pr_root: Path) -> dict[str, dict[str, Any]]:
    """Parse retail factions_server.zip:faction_init.con into {tag: info}."""
    fac_zip = pr_root / "mods" / "pr" / "content" / "factions_server.zip"
    if not fac_zip.is_file():
        return {}
    with zipfile.ZipFile(fac_zip) as zf:
        txt = zf.read("faction_init.con").decode("utf-8", errors="replace")
    blocks = re.split(r'(?i)(?:elseIf|if)\s+v_arg2\s*==\s*"([^"]+)"', txt)
    reg: dict[str, dict[str, Any]] = {}
    for i in range(1, len(blocks), 2):
        tag = blocks[i].strip().lower()
        body = blocks[i + 1]
        m_tn = re.search(r'(?i)gameLogic\.setTeamName\s+v_arg1\s+"([^"]+)"', body)
        kits = re.findall(r'(?i)gameLogic\.setKit\s+v_arg1\s+(\d+)\s+"([^"]+)"\s+"([^"]+)"', body)
        kit_map = {int(s): (k, sol) for s, k, sol in kits}
        default_sol = kit_map.get(2, kit_map.get(0, ("", f"pr_{_base_faction_dir(tag)}_soldier1")))[1]
        reg[tag] = {
            "team_name": m_tn.group(1) if m_tn else tag.upper(),
            "base": _base_faction_dir(tag),
            "default_soldier": default_sol,
            "kits": kit_map,
        }
    return reg


def list_faction_kits(pr_root: Path, faction: str) -> dict[str, list[tuple[int, str]]]:
    """Return {kit_name: [(itemIndex, weapon_template), ...]} for a faction."""
    base = _base_faction_dir(faction)
    pr_content = pr_root / "mods" / "pr" / "content"
    w_idx: dict[str, int] = {}
    with zipfile.ZipFile(pr_content / "objects_weapons_server.zip") as zw:
        for fn in zw.namelist():
            fl = fn.lower()
            if fl.startswith("weapons/handheld/") and fl.endswith(".tweak"):
                cur = None
                for l in zw.read(fn).decode("utf-8", errors="replace").splitlines():
                    m = re.match(r"(?i)\s*ObjectTemplate\.(?:activeSafe|create)\s+GenericFireArm\s+(\S+)", l)
                    if m:
                        cur = m.group(1).lower()
                    m2 = re.match(r"(?i)\s*ObjectTemplate\.itemIndex\s+(\d+)", l)
                    if m2 and cur:
                        w_idx[cur] = int(m2.group(1))

    kits: dict[str, list[tuple[int, str]]] = {}
    with zipfile.ZipFile(pr_content / "objects_common_server.zip") as zc:
        prefix = f"kits/{base}/"
        for fn in sorted(zc.namelist()):
            fl = fn.lower()
            if not fl.startswith(prefix) or not fl.endswith((".con", ".tweak")):
                continue
            # Prefer default/ folder when base faction has no variant suffix
            if faction.lower() == base and "/default/" not in fl and fl.count("/") >= 3:
                continue
            cur_kit = None
            for l in zc.read(fn).decode("utf-8", errors="replace").splitlines():
                m = re.match(r"(?i)\s*ObjectTemplate\.(?:create|activeSafe)\s+Kit\s+(\S+)", l)
                if m:
                    cur_kit = m.group(1).lower()
                    kits.setdefault(cur_kit, [])
                m2 = re.match(r"(?i)\s*ObjectTemplate\.addTemplate\s+(\S+)", l)
                if m2 and cur_kit:
                    t = m2.group(1).lower()
                    if t in w_idx:
                        entry = (w_idx[t], t)
                        if entry not in kits[cur_kit]:
                            kits[cur_kit].append(entry)
    for k in kits:
        kits[k].sort(key=lambda x: (x[0], x[1]))
    return kits


def _build_research_profile_script(profile: str, pitch: float = 0.60) -> tuple[int, list[str]]:
    """Built-in 30 Hz research scripts for ad-hoc live testing of any nation/weapon."""
    P = pitch
    if profile == "quick":
        # 3 settled ADS shots + 1 hipfire shot + brief crouch shot (~6.5s)
        return 195, [
            "0 48 ads_on 0 0 1",
            "0 54 phase 1 0 1",
            f"55 110 hold_aim 90.0 {P} 1",
            "56 108 tap 24 2 1",
            "112 130 recenter 0 0 2",
            "132 188 crouch_hold 0 0 2",
            "136 164 recenter 0 0 2",
            "166 167 fire 0 0 2",
            "170 195 recenter 0 0 2",
        ]
    if profile == "cadence":
        # Paced 1-taps -> rapid spam taps -> 2s decay check (~12s)
        return 360, [
            "0 48 ads_on 0 0 1",
            "0 54 phase 1 0 1",
            f"55 155 hold_aim 90.0 {P} 1",
            "56 152 tap 32 2 1",
            "156 176 recenter 0 0 2",
            "174 174 clear_dots 0 0 2",
            f"178 242 hold_aim 90.0 {P} 2",
            "178 240 tap 6 2 2",
            "244 360 recenter 0 0 3",
        ]
    if profile == "turn":
        # Tests horizontal vs vertical turnDev asymmetry in ADS (~11s)
        return 330, [
            "0 48 ads_on 0 0 1",
            "0 56 phase 1 0 1",
            "58 76 recenter 0 0 1",
            "78 79 fire 0 0 1",
            "82 96 recenter 0 0 2",
            "98 118 turn_rate 1.50 0.0 2",
            "119 139 turn_rate -1.50 0.0 2",
            "140 164 recenter 0 0 2",
            "166 176 turn_rate 0.0 -0.45 3",
            "177 187 turn_rate 0.0 0.45 3",
            "188 220 recenter 0 0 3",
            "222 223 fire 0 0 3",
            "226 330 recenter 0 0 3",
        ]
    if profile == "sniper":
        # Stand -> Crouch -> Prone (tests <=0.01f cliff) + vert turn (~18s)
        return 540, [
            "0 50 ads_on 0 0 1",
            "0 56 phase 1 0 1",
            "58 62 recenter 0 0 1",
            "64 65 fire 0 0 1",
            "76 236 crouch_hold 0 0 2",
            "80 218 recenter 0 0 2",
            "224 225 fire 0 0 2",
            "240 240 prone_toggle 0 0 3",
            "250 398 recenter 0 0 3",
            "396 396 clear_dots 0 0 3",
            "404 405 fire 0 0 3",
            "406 438 recenter 0 0 3",
            "442 460 turn_rate 0.60 0.0 4",
            "461 479 turn_rate -0.60 0.0 4",
            "480 492 recenter 0 0 4",
            "494 504 turn_rate 0.0 -0.55 4",
            "505 515 turn_rate 0.0 0.55 4",
            "516 540 recenter 0 0 4",
        ]
    if profile == "prone":
        # Prone-only weapons (e.g. PTRS-41, PzB 784, deployed bipod): go prone, settle 5.2s, ADS, fire 3 shots
        return 350, [
            "0 10 phase 1 0 1",
            "12 12 prone_toggle 0 0 1",
            "22 186 recenter 0 0 1",
            "118 186 ads_on 0 0 1",
            "188 190 recenter 0 0 2",
            "192 193 fire 0 0 2",
            "196 256 recenter 0 0 2",
            "258 259 fire 0 0 2",
            "262 322 recenter 0 0 2",
            "324 325 fire 0 0 2",
            "328 350 recenter 0 0 2",
        ]
    if profile == "stances":
        # Stand -> Crouch -> Prone -> Prone->Ctrl get-up (~19s)
        return 570, [
            "0 48 ads_on 0 0 1",
            "0 54 phase 1 0 1",
            "56 57 fire 0 0 1",
            "60 76 recenter 0 0 1",
            "78 134 crouch_hold 0 0 2",
            "82 110 recenter 0 0 2",
            "114 115 fire 0 0 2",
            "138 138 prone_toggle 0 0 3",
            "146 306 recenter 0 0 3",
            "310 311 fire 0 0 3",
            "316 376 recenter 0 0 3",
            "378 379 fire 0 0 3",
            "386 436 crouch_hold 0 0 4",
            "390 416 recenter 0 0 4",
            "418 419 fire 0 0 4",
            "440 460 recenter 0 0 4",
            "462 462 jump 0 0 4",
            "466 570 recenter 0 0 4",
        ]
    if profile == "shotgun":
        # Stand ADS -> Crouch ADS (1.00x!) -> Prone ADS (1.17x worse!) -> Jump test
        return 420, [
            "0 44 ads_on 0 0 1",
            "0 48 phase 1 0 1",
            "50 51 fire 0 0 1",
            "54 90 recenter 0 0 1",
            "92 146 crouch_hold 0 0 2",
            "96 122 recenter 0 0 2",
            "126 127 fire 0 0 2",
            "150 150 prone_toggle 0 0 3",
            "160 316 recenter 0 0 3",
            "320 321 fire 0 0 3",
            "326 356 crouch_hold 0 0 4",
            "360 360 jump 0 0 4",
            "382 406 recenter 0 0 4",
            "388 402 tap 4 2 4",
            "408 420 recenter 0 0 4",
        ]
    raise ValueError(f"Unknown research profile: {profile}")


def _patch_level_factions(
    mod_dst: Path,
    pr_mod: Path,
    map_name: str,
    team1_faction: str,
    team2_faction: str,
    layer: int = 64,
) -> None:
    """Create a disposable patched copy of <map_name>/server.zip with custom team factions.

    Never mutates PRBENCH_PR_ROOT; both DED_DIR and CLI_DIR receive byte-identical
    patched server.zip archives so networkable IDs, templates, and MD5 checks match 100%.
    """
    levels_dst = mod_dst / "levels"
    if levels_dst.is_symlink():
        levels_dst.unlink()
    levels_dst.mkdir(parents=True, exist_ok=True)
    pr_levels = pr_mod / "levels"
    for item in pr_levels.iterdir():
        if item.name.lower() == map_name.lower():
            continue
        _symlink_force(levels_dst / item.name, item)

    map_src = pr_levels / map_name
    map_dst = levels_dst / map_name
    if map_dst.is_symlink():
        map_dst.unlink()
    map_dst.mkdir(parents=True, exist_ok=True)

    for item in map_src.iterdir():
        if item.name.lower() == "server.zip":
            continue
        _symlink_force(map_dst / item.name, item)

    src_zip = map_src / "server.zip"
    dst_zip = map_dst / "server.zip"
    if dst_zip.exists() or dst_zip.is_symlink():
        dst_zip.unlink()
    assert not dst_zip.is_symlink(), f"Refusing to write through symlink: {dst_zip}"

    target_inits = {"init.con", f"init_aas{layer}.con"}
    pat_t1 = re.compile(r'(?im)^(\s*run\s+\S*faction_init\.con\s+1\s+)"[^"]*"(.*)$')
    pat_t2 = re.compile(r'(?im)^(\s*run\s+\S*faction_init\.con\s+2\s+)"[^"]*"(.*)$')

    buf = io.BytesIO()
    with zipfile.ZipFile(src_zip, "r") as zin, zipfile.ZipFile(
        buf, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=1
    ) as zout:
        for info in zin.infolist():
            raw = zin.read(info.filename)
            if info.filename.lower() in target_inits:
                txt = raw.decode("utf-8", errors="replace")
                txt = pat_t1.sub(rf'\1"{team1_faction}"\2', txt)
                txt = pat_t2.sub(rf'\1"{team2_faction}"\2', txt)
                raw = txt.encode("utf-8")
            # Preserve exact ZipInfo timestamp/metadata so DED & CLI produce byte-identical zips
            zi = zipfile.ZipInfo(info.filename, date_time=info.date_time)
            zi.compress_type = info.compress_type
            zi.external_attr = info.external_attr
            zout.writestr(zi, raw)

    dst_zip.write_bytes(buf.getvalue())


def _symlink_force(dst: Path, src: Path) -> None:
    if dst.is_symlink() and os.readlink(dst) == str(src):
        return
    if dst.exists() or dst.is_symlink():
        if dst.is_dir() and not dst.is_symlink():
            shutil.rmtree(dst)
        else:
            dst.unlink()
    dst.symlink_to(src)


def _patch_ded_gpm_cq_spawn_hook(
    mod_dst: Path,
    pr_mod: Path,
    pos: tuple[float, float, float],
    rot: tuple[float, float, float],
    kit_override: tuple[int, str, str] | None = None,
    server_trace_wine_path: str = "",
) -> None:
    py_dst = mod_dst / "python"
    if py_dst.is_symlink():
        py_dst.unlink()
    py_dst.mkdir(parents=True, exist_ok=True)
    pr_py = pr_mod / "python"
    for item in pr_py.iterdir():
        if item.name.lower() == "game":
            continue
        _symlink_force(py_dst / item.name, item)

    game_dst = py_dst / "game"
    if game_dst.is_symlink():
        game_dst.unlink()
    game_dst.mkdir(parents=True, exist_ok=True)
    pr_game = pr_py / "game"
    for item in pr_game.iterdir():
        if item.name.lower() in {
            "gamemodes",
            "realityconfig_local.py", "realityconfig_local.pyc",
            "realityconfig_private.py", "realityconfig_private.pyc",
        }:
            continue
        _symlink_force(game_dst / item.name, item)

    # Copy realityconfig_{local,private}.py locally in disposable DED_DIR and zero all KIT_LIMITS
    for cfg_base in ("realityconfig_local", "realityconfig_private"):
        for ext in (".pyc", ".py"):
            existing = game_dst / f"{cfg_base}{ext}"
            if existing.exists() or existing.is_symlink():
                existing.unlink()
        src_f = pr_game / f"{cfg_base}.py"
        if src_f.is_file():
            txt = src_f.read_text(encoding="utf-8", errors="replace")
            txt += (
                "\n# Disposable showcase override: allow solo spawn of any kit on test_bootcamp\n"
                "for _fac in C.get('KIT_LIMITS', {}):\n"
                "    for _k in C['KIT_LIMITS'][_fac]:\n"
                "        C['KIT_LIMITS'][_fac][_k] = 0\n"
                "for _lim in ('KIT_LIMIT_8', 'KIT_LIMIT_16', 'KIT_LIMIT_24', 'KIT_LIMIT_32', 'KIT_LIMIT_44', 'KIT_LIMITS_SQUAD'):\n"
                "    if _lim in C:\n"
                "        for _k in C[_lim]:\n"
                "            C[_lim][_k] = 99\n"
            )
            dst_py = game_dst / f"{cfg_base}.py"
            assert not dst_py.is_symlink(), f"Refusing to write through symlink: {dst_py}"
            dst_py.write_text(txt, encoding="utf-8")

    gm_dst = game_dst / "gamemodes"
    if gm_dst.is_symlink():
        gm_dst.unlink()
    gm_dst.mkdir(parents=True, exist_ok=True)
    pr_gm = pr_game / "gamemodes"
    for item in pr_gm.iterdir():
        if item.name.lower() in {"gpm_cq.py", "gpm_cq.pyc"}:
            continue
        _symlink_force(gm_dst / item.name, item)

    pyc = gm_dst / "gpm_cq.pyc"
    if pyc.exists() or pyc.is_symlink():
        pyc.unlink()

    kit_cmd = ""
    if kit_override is not None:
        kt_team, kt_name, kt_sol = kit_override
        kit_cmd = (
            f'        host.rcon_invoke(\'pythonHost.sendCommand "initkit" {kt_team} "2" "{kt_name}" "{kt_name}" "{kt_sol}"\')\n'
            f'        host.rcon_invoke(\'gameLogic.setKit {kt_team} 2 "{kt_name}" "{kt_sol}"\')\n'
        )

    hook_py = (
        "# Disposable deviation showcase gpm_cq.py (never touches retail install)\n"
        "import host\n"
        "import time\n"
        "import cq\n"
        "import game.realitytimer as rtimer\n"
        "import game.realitymemory as rmem\n"
        "\n"
        "_SPAWN_POS = (%.3f, %.3f, %.3f)\n"
        "_SPAWN_ROT = (%.3f, %.3f, %.3f)\n"
        "_SRV_CSV = r'''%s'''\n"
        "_SRV_T0 = [None]\n"
        "_SRV_PLAYER = [None]\n"
        "\n"
        "def _srv_write(row):\n"
        "    if not _SRV_CSV:\n"
        "        return\n"
        "    try:\n"
        "        with open(_SRV_CSV, 'a') as _f:\n"
        "            _f.write(row + '\\n')\n"
        "    except Exception:\n"
        "        pass\n"
        "\n"
        "def _unlock_all_kits_for_solo_range(*_args):\n"
        "    import sys\n"
        "    try:\n"
        "        for _mn, _m in list(sys.modules.items()):\n"
        "            if _m is None:\n"
        "                continue\n"
        "            if 'realityconfig' in _mn:\n"
        "                for _attr in ('C', 'CONFIG_DEFAULT'):\n"
        "                    _d = getattr(_m, _attr, None)\n"
        "                    if isinstance(_d, dict):\n"
        "                        if 'KIT_LIMITS' in _d and isinstance(_d['KIT_LIMITS'], dict):\n"
        "                            for _fac in _d['KIT_LIMITS']:\n"
        "                                for _k in _d['KIT_LIMITS'][_fac]:\n"
        "                                    _d['KIT_LIMITS'][_fac][_k] = 0\n"
        "                        for _lim in ('KIT_LIMIT_8', 'KIT_LIMIT_16', 'KIT_LIMIT_24', 'KIT_LIMIT_32', 'KIT_LIMIT_44', 'KIT_LIMITS_SQUAD'):\n"
        "                            if _lim in _d and isinstance(_d[_lim], dict):\n"
        "                                for _k in _d[_lim]:\n"
        "                                    _d[_lim][_k] = 99\n"
        "        import game.realitykits as rkits\n"
        "        rkits.LimitationsEnabled = False\n"
        "        rkits.killPlayer = lambda *a, **kw: None\n"
        "        rkits.checkSelectedKitSquad = lambda *a, **kw: None\n"
        "        rkits.SpawnBlockHandler = lambda *a, **kw: None\n"
        "        rkits.getKitLimit = lambda *a, **kw: 99\n"
        "        rkits.getKitLimitFaction = lambda *a, **kw: 0\n"
        "        rkits.getKitLimitSquad = lambda *a, **kw: 99\n"
        "        rkits.validSquadChange = lambda *a, **kw: True\n"
        "        rkits.validSquadNumbers = lambda *a, **kw: True\n"
        "        rkits.validSquadAllocation = lambda *a, **kw: True\n"
        "        rkits.checkSquadAllocation = lambda *a, **kw: True\n"
        "        rkits.isKitSelectable = lambda *a, **kw: True\n"
        "        rkits.isValidKit = lambda *a, **kw: True\n"
        "        rkits.validTeamKit = lambda *a, **kw: True\n"
        "        rkits.neededSquadMembers = lambda *a, **kw: 0\n"
        "        rkits.onPickupInvalidSelectKit = lambda *a, **kw: None\n"
        "        rkits.tkLimitedKit = lambda *a, **kw: None\n"
        "        rkits.damageWhenLost = lambda *a, **kw: None\n"
        "        if hasattr(rkits, 'g_kits_limits_factions') and isinstance(rkits.g_kits_limits_factions, dict):\n"
        "            for _fac in rkits.g_kits_limits_factions:\n"
        "                for _k in rkits.g_kits_limits_factions[_fac]:\n"
        "                    rkits.g_kits_limits_factions[_fac][_k] = 0\n"
        "        if hasattr(rkits, 'unlimitedKits'):\n"
        "            for _uk in ('officer', 'support', 'specialist', 'assault', 'medic', 'rifleman', 'riflemanat', 'sniper', 'mg', 'marksman'):\n"
        "                try:\n"
        "                    if isinstance(rkits.unlimitedKits, list) and _uk not in rkits.unlimitedKits:\n"
        "                        rkits.unlimitedKits.append(_uk)\n"
        "                    elif isinstance(rkits.unlimitedKits, set):\n"
        "                        rkits.unlimitedKits.add(_uk)\n"
        "                except Exception:\n"
        "                    pass\n"
        "    except Exception:\n"
        "        pass\n"
        "    try:\n"
        "        import game.realityconfig_common as rcc\n"
        "        if hasattr(rcc, 'KIT_LIMITS'):\n"
        "            for fac in rcc.KIT_LIMITS:\n"
        "                for k in rcc.KIT_LIMITS[fac]:\n"
        "                    rcc.KIT_LIMITS[fac][k] = 0\n"
        "    except Exception:\n"
        "        pass\n"
        "    try:\n"
        "%s"
        "        pass\n"
        "    except Exception:\n"
        "        pass\n"
        "\n"
        "def _place_soldier(player):\n"
        "    try:\n"
        "        body = player.getDefaultVehicle()\n"
        "        if body is not None:\n"
        "            body.setPosition(_SPAWN_POS)\n"
        "            body.setRotation(_SPAWN_ROT)\n"
        "    except Exception:\n"
        "        pass\n"
        "\n"
        "def _on_player_spawn(player, soldier):\n"
        "    if not player.isAIPlayer():\n"
        "        _SRV_PLAYER[0] = player\n"
        "        if _SRV_T0[0] is None:\n"
        "            _SRV_T0[0] = time.time()\n"
        "        _place_soldier(player)\n"
        "        rtimer.fireOnce(_place_soldier, 0.35, player)\n"
        "\n"
        "def _on_wep_change(player, oldW, newW):\n"
        "    try:\n"
        "        if player.isAIPlayer():\n"
        "            return\n"
        "        _SRV_PLAYER[0] = player\n"
        "        now = time.time()\n"
        "        if _SRV_T0[0] is None:\n"
        "            _SRV_T0[0] = now\n"
        "        dc = rmem.getWeaponsDeviationComponent(newW) if newW else None\n"
        "        wname = newW.templateName if newW else 'None'\n"
        "        if dc is not None:\n"
        "            _srv_write('%%.4f,SWITCH,%%s,%%.5f,%%.5f,%%.5f,%%.5f,%%.5f,%%.4f' %% (\n"
        "                now, wname, dc.deviationActual, dc.deviationPenaltyMisc,\n"
        "                dc.deviationPenaltyFire, dc.deviationPenaltySpeed,\n"
        "                dc.deviationPenaltyRotate, dc.deviationPenaltyMultiplierPose))\n"
        "        else:\n"
        "            _srv_write('%%.4f,SWITCH,%%s,0,0,0,0,0,1' %% (now, wname))\n"
        "    except Exception:\n"
        "        pass\n"
        "\n"
        "def _poll_srv_dev(*_a):\n"
        "    try:\n"
        "        p = _SRV_PLAYER[0]\n"
        "        if p is None:\n"
        "            return\n"
        "        pw = p.getPrimaryWeapon()\n"
        "        if pw is None:\n"
        "            return\n"
        "        dc = rmem.getWeaponsDeviationComponent(pw)\n"
        "        if dc is None:\n"
        "            return\n"
        "        _srv_write('%%.4f,POLL,%%s,%%.5f,%%.5f,%%.5f,%%.5f,%%.5f,%%.4f' %% (\n"
        "            time.time(), pw.templateName, dc.deviationActual, dc.deviationPenaltyMisc,\n"
        "            dc.deviationPenaltyFire, dc.deviationPenaltySpeed,\n"
        "            dc.deviationPenaltyRotate, dc.deviationPenaltyMultiplierPose))\n"
        "    except Exception:\n"
        "        pass\n"
        "\n"
        "def _on_player_connect(player):\n"
        "    _unlock_all_kits_for_solo_range()\n"
        "\n"
        "def init():\n"
        "    cq.init()\n"
        "    _unlock_all_kits_for_solo_range()\n"
        "    rtimer.fireOnce(_unlock_all_kits_for_solo_range, 0.5)\n"
        "    if _SRV_CSV:\n"
        "        try:\n"
        "            with open(_SRV_CSV, 'w') as _f:\n"
        "                _f.write('unix_s,event,weapon,srv_dev,srv_misc,srv_fire,srv_speed,srv_turn,srv_pose\\n')\n"
        "        except Exception:\n"
        "            pass\n"
        "    host.registerHandler('PlayerConnect', _on_player_connect, 1)\n"
        "    host.registerHandler('PlayerSpawn', _on_player_spawn, 1)\n"
        "    host.registerHandler('PlayerChangeWeapon', _on_wep_change, 1)\n"
        "    rtimer.repeatingTask(_poll_srv_dev, 0.05)\n"
        "\n"
        "def deinit():\n"
        "    cq.deinit()\n"
    ) % (pos[0], pos[1], pos[2], rot[0], rot[1], rot[2], server_trace_wine_path, kit_cmd)
    dst_gpm = gm_dst / "gpm_cq.py"
    assert not dst_gpm.is_symlink(), f"Refusing to write through symlink: {dst_gpm}"
    dst_gpm.write_text(hook_py, encoding="utf-8")


def prepare_isolated_dir(
    dst_dir: Path,
    pr_root: Path,
    *,
    server_port: int | None = None,
    map_name: str = "test_bootcamp",
    gamemode: str = "gpm_cq",
    layer: int = 64,
    spawn_pos: tuple[float, float, float] = DEFAULT_SPAWN_POS,
    spawn_rot: tuple[float, float, float] = DEFAULT_SPAWN_ROT,
    kit_override: tuple[int, str, str] | None = None,
    team1_faction: str | None = None,
    team2_faction: str | None = None,
    server_trace_wine_path: str = "",
) -> None:
    dst_dir.mkdir(parents=True, exist_ok=True)
    copy_names = {"PRBF2.exe", "PRBF2_w32ded.exe", "RendDX9.dll", "rhooks.dll"}
    skip_names = {"mods", "d3d9.dll", "temp", "demos", "admin", "pr_opti.dll", "pr_qol.dll"}

    for item in pr_root.iterdir():
        if item.name in skip_names:
            continue
        dst = dst_dir / item.name
        if item.name in copy_names:
            if not dst.is_file() or dst.is_symlink() or dst.stat().st_size != item.stat().st_size:
                if dst.exists() or dst.is_symlink():
                    dst.unlink()
                shutil.copy2(item, dst)
        else:
            _symlink_force(dst, item)

    for local_dir in ("temp", "demos", "admin"):
        d = dst_dir / local_dir
        if d.is_symlink():
            d.unlink()
        d.mkdir(exist_ok=True)
    pr_admin = pr_root / "admin"
    if pr_admin.is_dir():
        for af in pr_admin.iterdir():
            if af.is_file() and af.suffix.lower() not in {".log", ".dat"}:
                shutil.copy2(af, dst_dir / "admin" / af.name)

    if server_port is None:
        for fn, src in [("d3d9.dll", HOOK_DLL), ("pr_opti.dll", OPTI_DLL), ("pr_qol.dll", QOL_DLL)]:
            dst = dst_dir / fn
            if dst.exists() or dst.is_symlink():
                dst.unlink()
            shutil.copy2(src, dst)

    mod_root = dst_dir / "mods"
    mod_root.mkdir(parents=True, exist_ok=True)
    for sib in (pr_root / "mods").iterdir():
        if sib.name.lower() == "pr":
            continue
        _symlink_force(mod_root / sib.name, sib)

    mod_dst = mod_root / "pr"
    mod_dst.mkdir(parents=True, exist_ok=True)
    pr_mod = pr_root / "mods" / "pr"
    custom_factions = bool(team1_faction or team2_faction)
    skip_mod = {"settings"} | ({"python"} if server_port is not None else set()) | ({"levels"} if custom_factions else set())
    for item in pr_mod.iterdir():
        if item.name.lower() in skip_mod:
            continue
        _symlink_force(mod_dst / item.name, item)

    if custom_factions:
        _patch_level_factions(
            mod_dst,
            pr_mod,
            map_name,
            team1_faction or "us",
            team2_faction or "usa",
            layer=layer,
        )

    set_dst = mod_dst / "settings"
    if set_dst.is_symlink():
        set_dst.unlink()
    set_dst.mkdir(parents=True, exist_ok=True)
    for item in (pr_mod / "settings").iterdir():
        dst = set_dst / item.name
        if dst.is_symlink():
            dst.unlink()
        if item.is_file():
            shutil.copy2(item, dst)
        elif item.is_dir():
            _symlink_force(dst, item)

    if server_port is not None:
        (set_dst / "maplist.con").write_text(
            f'maplist.append "{map_name}" "{gamemode}" {layer}\n', encoding="utf-8"
        )
        ss = (set_dst / "serversettings.con").read_text(encoding="utf-8", errors="replace")
        ss = ss.replace("sv.serverPort 16568", f"sv.serverPort {server_port}")
        ss = ss.replace("sv.gameSpyPort 29901", "sv.gameSpyPort 29900")
        ss = ss.replace("sv.internet 1", "sv.internet 0")
        ss = ss.replace("sv.useGlobalRank 1", "sv.useGlobalRank 0")
        ss = ss.replace("sv.startDelay 15", "sv.startDelay 0")
        ss = ss.replace("sv.spawnTime 10", "sv.spawnTime 1")
        ss = ss.replace("sv.autoBalanceTeam 1", "sv.autoBalanceTeam 0")
        (set_dst / "serversettings.con").write_text(ss, encoding="utf-8")
        if gamemode == "gpm_cq":
            _patch_ded_gpm_cq_spawn_hook(
                mod_dst, pr_mod, spawn_pos, spawn_rot,
                kit_override=kit_override,
                server_trace_wine_path=server_trace_wine_path,
            )


def wait_for_udp_port(port: int, timeout: float = 25.0) -> bool:
    t0 = time.monotonic()
    needle = f":{port}"
    while time.monotonic() - t0 < timeout:
        out = subprocess.check_output(["ss", "-uln"], text=True)
        if needle in out:
            return True
        time.sleep(0.3)
    return False


def ensure_prefix_ready(rt: prbench.WineRuntime, width: int, height: int) -> None:
    rt.ensure_initialized(wined3d=False)
    prbench.seed_video_profile(rt, width, height, quality="high", aa="Off")
    reg_env = rt.base_env()
    for reg_args in [
        ["reg", "add", r"HKCU\Software\Wine\WineDbg", "/v", "ShowCrashDialog", "/t", "REG_DWORD", "/d", "0", "/f"],
        ["reg", "add", r"HKLM\SOFTWARE\Project Reality\Project Reality: BF2\Key", "/ve", "/t", "REG_SZ", "/d", "M1000AAAA1111BBBB2222CCCC", "/f", "/reg:32"],
        ["reg", "add", r"HKLM\SOFTWARE\Project Reality\Project Reality: BF2", "/v", "Key", "/t", "REG_SZ", "/d", "M1000AAAA1111BBBB2222CCCC", "/f", "/reg:32"],
    ]:
        subprocess.run(rt.build_cmd(Path(reg_args[0]), reg_args[1:]), env=reg_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def run_scenario(
    rt: prbench.WineRuntime,
    pr_root: Path,
    name: str,
    spec: dict[str, Any],
    *,
    out_root: Path,
    width: int,
    height: int,
    fps: int,
    draw_overlay: bool,
) -> bool:
    out_dir = out_root / name
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    video_out = out_root / f"{name}_raw.mp4"
    srv_csv = out_dir / "server_dev_trace.csv"

    script_path = out_dir / "script.txt"
    script_path.write_text("\n".join(spec["script"]) + "\n", encoding="utf-8")

    t1_fac = spec.get("team1_faction")
    t2_fac = spec.get("team2_faction")
    prepare_isolated_dir(
        DED_DIR,
        pr_root,
        server_port=16567,
        map_name=spec["map"],
        gamemode=spec["gamemode"],
        layer=spec["layer"],
        kit_override=spec.get("kit_override"),
        team1_faction=t1_fac,
        team2_faction=t2_fac,
        server_trace_wine_path=prbench.to_wine_path(srv_csv),
    )
    prepare_isolated_dir(
        CLI_DIR,
        pr_root,
        map_name=spec["map"],
        gamemode=spec["gamemode"],
        layer=spec["layer"],
        team1_faction=t1_fac,
        team2_faction=t2_fac,
    )

    senv = rt.base_env()
    senv["WINEDLLOVERRIDES"] = "winedbg.exe=d"
    srv = subprocess.Popen(
        rt.build_cmd(DED_DIR / "PRBF2_w32ded.exe", ["+modPath", "mods/pr", "+noStatusMonitor", "1", "+dedicated", "1"]),
        cwd=str(DED_DIR),
        env=senv,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    fifo_path = out_dir / "dev_video.raw.fifo"
    if fifo_path.exists():
        fifo_path.unlink()
    os.mkfifo(fifo_path)

    ffmpeg_cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
        "-f", "rawvideo", "-pix_fmt", "bgr0",
        "-s", f"{width}x{height}", "-r", str(fps),
        "-i", str(fifo_path),
        "-c:v", "h264_nvenc", "-preset", "p5", "-tune", "hq",
        "-rc", "vbr", "-cq", "13", "-b:v", "0",
        "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        str(video_out),
    ]
    ffmpeg_proc = subprocess.Popen(ffmpeg_cmd)
    cli: subprocess.Popen[bytes] | None = None

    try:
        t0 = time.monotonic()
        if not wait_for_udp_port(16567, timeout=25.0):
            print(f"[{name}] Timed out waiting for PRBF2_w32ded.exe on :16567", flush=True)
            return False
        print(f"[{name}] Server ready ({spec['map']} {spec['gamemode']} {spec['layer']}) in {time.monotonic()-t0:.2f}s", flush=True)
        time.sleep(1.5)

        cenv = rt.base_env()
        cenv["WINEDLLOVERRIDES"] = "d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b;winedbg.exe=d"
        cenv["PRBENCH_DEVIATION_SHOWCASE"] = "1"
        cenv["PRBENCH_DEV_SCRIPT"] = prbench.to_wine_path(script_path)
        cenv["PRBENCH_DEV_TEAM"] = str(spec["team"])
        cenv["PRBENCH_DEV_KIT"] = str(spec["kit"])
        cenv["PRBENCH_DEV_UNLOCK"] = str(spec["unlock"])
        cenv["PRBENCH_DEV_WEAPON_SLOT"] = str(spec.get("weapon_slot", 0))
        cenv["PRBENCH_DEV_DRAW_WAIT_MS"] = str(spec.get("draw_wait_ms", 3200))
        cenv["PRBENCH_DEV_YAW"] = str(spec["yaw"])
        cenv["PRBENCH_DEV_PITCH"] = str(spec["pitch"])
        cenv["PRBENCH_DEV_DIST_M"] = "40.2"
        cenv["PRBENCH_DEV_DRAW_OVERLAY"] = "1" if draw_overlay else "0"
        cenv["PRBENCH_DEV_TOTAL_TICKS"] = str(spec["total_ticks"])
        cenv["PRBENCH_OUT_DIR"] = prbench.to_wine_path(out_dir)
        cenv["PRBENCH_LABEL"] = name
        cenv["PRBENCH_AUTO_JOIN"] = "1"
        cenv["PRBENCH_AUTO_RECORD"] = "0"
        cenv["PRBENCH_MIN_3D_DC"] = "120"
        cenv["PRBENCH_OVERLAY"] = "0"
        cenv["PRBENCH_HIDE_HUD"] = "1"
        cenv["PRBENCH_HIDE_CURSOR"] = "1"
        cenv["PRBENCH_VIDEO_OUT"] = prbench.to_wine_path(fifo_path)
        cenv["PRBENCH_OPT_DLL"] = prbench.to_wine_path(CLI_DIR / "pr_opti.dll")
        cenv["PRBENCH_QOL_DLL"] = prbench.to_wine_path(CLI_DIR / "pr_qol.dll")
        cenv["PR_QOL_FLAGS"] = f"fps_cap_game={fps};fps_cap_unfocused={fps};raw_input=1;status_overlay=0;check_updates=0"
        cenv["PR_OPTI_FLAGS"] = "status_overlay=0;check_updates=0"

        cli = subprocess.Popen(
            rt.build_cmd(
                CLI_DIR / "PRBF2.exe",
                [
                    "+modPath", "mods/pr", "+multi", "1", "+restart", "1",
                    "+fullscreen", "0", "+szx", str(width), "+szy", str(height),
                    "+joinServer", "127.0.0.1", "+port", "16567",
                    "+playerName", "PRDevShowcase",
                ],
            ),
            cwd=str(CLI_DIR),
            env=cenv,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        t1 = time.monotonic()
        timeout_s = max(85.0, spec["total_ticks"] / 30.0 + 60.0)
        while time.monotonic() - t1 < timeout_s:
            if cli.poll() is not None:
                break
            time.sleep(0.1)

        rc = cli.poll()
        trace_csv = out_dir / "deviation_trace.csv"
        shots_csv = out_dir / "deviation_shots.csv"
        n_frames = max(0, len(trace_csv.read_text().splitlines()) - 1) if trace_csv.is_file() else 0
        n_shots = max(0, len(shots_csv.read_text().splitlines()) - 1) if shots_csv.is_file() else 0
        n_srv = max(0, len(srv_csv.read_text().splitlines()) - 1) if srv_csv.is_file() else 0
        print(
            f"[{name}] Client exited rc={rc} in {time.monotonic()-t1:.1f}s | "
            f"frames={n_frames} shots={n_shots} srv_rows={n_srv}",
            flush=True,
        )
        return rc == 0 and n_frames > 30 and n_shots > 0
    finally:
        for p in (cli, srv):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    p.kill()
        try:
            ffmpeg_proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            ffmpeg_proc.terminate()
            try:
                ffmpeg_proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                ffmpeg_proc.kill()
        if fifo_path.exists():
            fifo_path.unlink()


def main() -> int:
    ap = argparse.ArgumentParser(
        description="PR:BF2 live weapon deviation showcase & multi-nation research harness (1080p60)"
    )
    ap.add_argument("--pr-root", default=os.environ.get("PRBENCH_PR_ROOT", "/run/media/eon/ssd1/games/prbf2"))
    ap.add_argument("--out-root", default=str(BENCH_DIR / "results" / "deviation_showcase_v2"))
    ap.add_argument("--scenarios", nargs="+", help="Specific built-in scenario names to run")
    ap.add_argument("--all", action="store_true", help="Run all built-in deviation showcase scenarios")
    ap.add_argument("--list", action="store_true", help="List built-in showcase scenarios")
    ap.add_argument("--list-factions", action="store_true", help="List all retail PR factions from faction_init.con")
    ap.add_argument("--all-variants", action="store_true", help="With --list-factions, include _sp/_night/_para/_iron/_ziptie variants")
    ap.add_argument("--list-kits", metavar="FACTION", help="List kits and slotted weapons for a faction (e.g. gb, ru, pl, ww2rus)")
    # Multi-nation ad-hoc research mode
    ap.add_argument("--faction", help="Spawn on Team 2 as this PR faction (patches disposable map server.zip)")
    ap.add_argument("--team1", help="Override Team 1 faction in disposable map server.zip (default: us)")
    ap.add_argument("--team2", help="Override Team 2 faction in disposable map server.zip (default: usa or --faction)")
    ap.add_argument("--team", type=int, default=2, choices=[1, 2], help="Team to join in ad-hoc research mode (default: 2)")
    ap.add_argument("--kit-name", help="Exact kit template name to bind to spawn slot 2 (e.g. gb_specialist_alt, pl_sniper, ww2rus_riflemanat)")
    ap.add_argument("--soldier", help="Optional soldier template override (auto-resolved from faction_init.con if omitted)")
    ap.add_argument("--weapon-slot", type=int, default=0, help="Weapon itemIndex slot to select after spawn (0 = default primary)")
    ap.add_argument("--draw-wait-ms", type=int, default=5200, help="Wait ms after spawn/weapon select before tick 0 (default: 5200)")
    ap.add_argument(
        "--profile",
        choices=["quick", "cadence", "turn", "sniper", "prone", "stances", "shotgun"],
        default="quick",
        help="Built-in 30 Hz choreography profile for ad-hoc --faction research runs",
    )
    ap.add_argument("--script", help="Path to custom 30 Hz script file for ad-hoc --faction research runs")
    ap.add_argument("--label", help="Output folder / video label for ad-hoc --faction research runs")
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--no-overlay", action="store_true")
    args = ap.parse_args()

    pr_root = Path(args.pr_root).expanduser().resolve()

    if args.list:
        for k, v in SCENARIOS.items():
            print(f"  {k:15s} | {v['weapon']:54s} | {v['total_ticks']/30.0:4.1f}s | {v['title']}")
        return 0

    if args.list_factions:
        reg = load_faction_registry(pr_root)
        tags = sorted(reg) if args.all_variants else sorted(t for t, d in reg.items() if t == d["base"])
        print(f"PR Factions ({len(tags)}):")
        for t in tags:
            d = reg[t]
            r2 = d["kits"].get(2, ("?", "?"))
            print(f"  {t:18s} | team={d['team_name']:12s} | rifleman={r2[0]:24s} | soldier={d['default_soldier']}")
        return 0

    if args.list_kits:
        reg = load_faction_registry(pr_root)
        tag = args.list_kits.lower()
        if tag not in reg:
            print(f"Unknown faction '{tag}'. Run --list-factions to see valid tags.", file=sys.stderr)
            return 2
        kits = list_faction_kits(pr_root, tag)
        print(f"Kits for '{tag}' ({len(kits)} kits, default soldier: {reg[tag]['default_soldier']}):")
        for kname, wlist in sorted(kits.items()):
            wstr = ", ".join(f"[{idx}]{w}" for idx, w in wlist)
            print(f"  {kname:30s} | {wstr}")
        return 0

    adhoc_mode = bool(args.faction or args.team1 or args.team2 or args.kit_name)
    chosen_specs: list[tuple[str, dict[str, Any]]] = []

    if adhoc_mode:
        reg = load_faction_registry(pr_root)
        t1 = (args.team1 or "us").lower()
        t2 = (args.team2 or args.faction or "usa").lower()
        for t in (t1, t2):
            if t not in reg:
                print(f"Unknown faction '{t}'. Run --list-factions to see valid tags.", file=sys.stderr)
                return 2
        active_fac = t1 if args.team == 1 else t2
        fac_info = reg[active_fac]
        kit_override = None
        kit_label = fac_info["kits"].get(2, (f"{active_fac}_rifleman", fac_info["default_soldier"]))[0]
        if args.kit_name:
            sol = args.soldier or fac_info["default_soldier"]
            kit_override = (args.team, args.kit_name, sol)
            kit_label = args.kit_name
        if args.script:
            script_lines = [l.strip() for l in Path(args.script).read_text(encoding="utf-8").splitlines() if l.strip() and not l.strip().startswith("#")]
            max_t = max((int(l.split()[1]) for l in script_lines if len(l.split()) >= 2 and l.split()[1].isdigit()), default=240)
            total_ticks = max_t + 10
        else:
            total_ticks, script_lines = _build_research_profile_script(args.profile)
        label = args.label or f"res_{active_fac}_{kit_label}_s{args.weapon_slot}_{args.profile}"
        chosen_specs.append((
            label,
            {
                "title": f"RESEARCH: {active_fac.upper()} · {kit_label} (slot {args.weapon_slot}, {args.profile})",
                "weapon": f"{active_fac.upper()} {kit_label} slot {args.weapon_slot}",
                "map": "test_bootcamp",
                "gamemode": "gpm_cq",
                "layer": 64,
                "team": args.team,
                "kit": 2,
                "unlock": 0,
                "team1_faction": t1,
                "team2_faction": t2,
                "kit_override": kit_override,
                "weapon_slot": args.weapon_slot,
                "draw_wait_ms": args.draw_wait_ms,
                "yaw": 90.0,
                "pitch": 0.60,
                "total_ticks": total_ticks,
                "script": script_lines,
            },
        ))
    else:
        chosen = list(SCENARIOS.keys()) if args.all else (args.scenarios or [])
        if not chosen:
            ap.print_help()
            return 0
        for name in chosen:
            if name not in SCENARIOS:
                print(f"Unknown scenario: {name} (available: {', '.join(SCENARIOS)})", file=sys.stderr)
                return 2
            chosen_specs.append((name, SCENARIOS[name]))

    out_root = Path(args.out_root).expanduser().resolve()
    out_root.mkdir(parents=True, exist_ok=True)

    ns = argparse.Namespace(wine=None, wineserver=None, prefix=None, proton=None, compatdata=None)
    rt = prbench.resolve_runtime(ns)
    ensure_prefix_ready(rt, args.width, args.height)

    for name, spec in chosen_specs:
        ok = run_scenario(
            rt,
            pr_root,
            name,
            spec,
            out_root=out_root,
            width=args.width,
            height=args.height,
            fps=args.fps,
            draw_overlay=not args.no_overlay,
        )
        log_f = out_root / name / "deviation_showcase.log"
        if log_f.is_file():
            print(f"=== {name} log ===")
            print(log_f.read_text(errors="ignore").rstrip())
        if not ok:
            print(f"[{name}] FAILED!", file=sys.stderr)
            return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
