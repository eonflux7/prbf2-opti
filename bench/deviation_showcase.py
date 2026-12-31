#!/usr/bin/env python3
"""Automated retail PR:BF2 live deviation showcase capture harness.

Spins up a disposable local headless PRBF2_w32ded.exe on UDP 16567 and connects a
retail PRBF2.exe client (zero added latency) on test_bootcamp's 40m shooting range.
Records 1280x720@60fps video with live baked 1-sigma/2-sigma projected deviation
cones and 3D bullet impact pips, plus frame-synced deviation_trace.csv and
per-projectile deviation_shots.csv from DeviationComp::postFire.

All staging is 100% non-destructive under bench/runtime_dev_{ded,cli}; never mutates
PRBENCH_PR_ROOT.

Usage:
  python3 bench/deviation_showcase.py --scenarios m4_cadence
  python3 bench/deviation_showcase.py --all
  python3 bench/deviation_showcase.py --list
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import time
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

# test_bootcamp shooting range: 40.2m clear lane facing fixed target board at (-283.8, 25.0, 24.7)
DEFAULT_SPAWN_POS = (-324.0, 25.05, 24.7)
DEFAULT_SPAWN_ROT = (90.0, 0.0, 0.0)


def _build_scenarios() -> dict[str, dict[str, Any]]:
    """Tick-exact 30 Hz choreography scripts for each live weapon/mechanic chapter."""
    # Initial standing pitch; hook computes dynamic 3D aim from live g_cam.pos to the 40.2m target chest.
    P = 0.60
    return {
        "m4_cadence": {
            "title": "RIFLE CADENCE: 1-TAPS vs RAPID SPAM vs 3-RD BURSTS",
            "weapon": "M4A1 ACOG 4x (5.56mm Carbine, Single & 3-Rd Burst)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,  # usa_rifleman -> usrif_m4scope (Single + 3-rd Burst 900 RPM)
            "weapon_slot": 0,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 380,
            "script": [
                # Enter ADS immediately (zoomDelay=0.4s = 12 ticks)
                "0 0 ads_toggle 0 0 1",
                "0 29 phase 1 0 1",
                # Phase 1: Paced 1-taps (~0.93s spacing > 0.72s fireDev reset) with gentle aim hold
                f"30 135 hold_aim 90.0 {P} 1",
                "30 135 tap 28 2 1",
                # Transition -> clear dots & recenter aim
                f"136 156 recenter 90.0 {P} 1",
                "154 154 clear_dots 0 0 2",
                # Phase 2: Rapid spam 1-taps (0.20s spacing -> staircases to fireDevMax=1.012!)
                f"158 222 hold_aim 90.0 {P} 2",
                "158 220 tap 6 2 2",
                # Transition -> recenter, clear dots, switch to 3-round Burst!
                f"224 256 recenter 90.0 {P} 2",
                "232 232 firemode_toggle 0 0 3",
                "254 254 clear_dots 0 0 3",
                # Phase 3: 3-round bursts (900 RPM, zero decay during burst, full reset between)
                f"258 365 hold_aim 90.0 {P} 3",
                "258 360 tap 38 4 3",
                f"366 380 recenter 90.0 {P} 3",
            ],
        },
        "m240b_gpmg": {
            "title": "FULL AUTO vs BURSTS + 59x VERTICAL TURN ASYMMETRY",
            "weapon": "M240B ELCAN (7.62mm GPMG · 600 RPM · pitchAdd 0.594 vs yawAdd 0.0101!)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_mg", "pr_usa_soldier3"),
            "weapon_slot": 0,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 420,
            "script": [
                "0 0 ads_toggle 0 0 1",
                "0 54 phase 1 0 1",  # wait zoomDelay 1.5s (45 ticks)
                # Phase 1: Controlled 3-4 rd 600 RPM auto bursts (clean reset between bursts!)
                "55 162 hold_aim 0 0 1",
                "55 158 tap 36 8 1",
                "163 188 recenter 0 0 1",
                "186 186 clear_dots 0 0 2",
                # Phase 2: Sustained Full-Auto mag dump (zero decay while holding LMB!)
                "192 252 hold_aim 0 0 2",
                "192 252 fire 0 0 2",
                "254 295 recenter 0 0 2",
                "292 292 clear_dots 0 0 3",
                # Phase 3: HIDDEN 59x ASYMMETRY — Fast HORIZONTAL sweep (yawAdd=0.0101 -> ~0.000!)
                "298 314 turn_rate 1.25 0.0 3",
                "315 331 turn_rate -1.25 0.0 3",
                "332 346 recenter 0 0 3",
                # Phase 4: Same speed VERTICAL pitch sweep (pitchAdd=0.594 -> 59x EXPLOSION!)
                "350 360 turn_rate 0.0 -0.65 4",
                "361 371 turn_rate 0.0 0.65 4",
                "372 420 recenter 0 0 4",
            ],
        },
        "ads_vs_hip": {
            "title": "HIPFIRE vs ADS: INSTANT 3.3x CONE REDUCTION",
            "weapon": "M4A1 Aimpoint 1x (devModZoom = 0.30, Instant Tick-1 Drop)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_rifleman_alt", "pr_usa_soldier1"),
            "weapon_slot": 0,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 300,
            "script": [
                "0 14 phase 1 0 1",
                # Phase 1: Standing Hipfire (zoomMod = 1.00x -> wide cone!)
                f"15 112 hold_aim 90.0 {P} 1",
                "15 110 tap 16 2 1",
                f"114 148 recenter 90.0 {P} 1",
                "124 124 ads_toggle 0 0 2",
                "148 148 clear_dots 0 0 2",
                # Phase 2: Standing ADS (zoomMod = 0.30x -> 3.33x tighter!)
                f"155 278 hold_aim 90.0 {P} 2",
                "155 275 tap 20 2 2",
                "279 300 phase 2 0 2",
            ],
        },
        "stances_move": {
            "title": "STANCES, MOVEMENT, TURNING & THE PRONE TRAP",
            "weapon": "M4A1 ACOG 4x (Stand 1.52x / Crouch 1.14x / Prone 1.00x)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "weapon_slot": 0,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 545,
            "script": [
                "0 0 ads_toggle 0 0 1",
                "0 28 phase 1 0 1",
                # Phase 1: Standing ADS reference shot
                "29 30 fire 0 0 1",
                f"34 55 recenter 90.0 {P} 1",
                # Phase 2: Crouch hold -> ZERO miscDev penalty, instant -25% spread!
                "58 112 crouch_hold 0 0 2",
                "60 70 recenter 0 0 2",
                "74 75 fire 0 0 2",
                "78 92 hold_aim 0 0 2",
                "96 97 fire 0 0 2",
                # Release crouch_hold -> stands back up smoothly with ZERO miscDev penalty!
                "114 126 recenter 0 0 2",
                "124 124 clear_dots 0 0 3",
                # Phase 3: Strafe movement -> speedDev climbs (no decay while rising!), then settles
                "128 150 strafe 1.0 0 3",
                "151 174 strafe -1.0 0 3",
                "175 224 recenter 0 0 3",
                # Phase 4: Mouse turn flick -> turnDev spikes & settles rapidly
                "225 232 turn_rate 0.70 0.0 4",
                "233 240 turn_rate -0.70 0.0 4",
                "241 268 recenter 0 0 4",
                "267 267 clear_dots 0 0 5",
                # Phase 5: THE PRONE TRAP -> miscDevAddJump = +10.56 (5.00s full settle!)
                "270 270 prone_toggle 0 0 5",
                # Pitch smoothly UP onto the 40m target chest while prone before firing!
                "278 294 recenter 0 0 5",
                # Fire 1 impatient shot mid-settle while cone is blown out (aimed straight at target!)
                "300 301 fire 0 0 5",
                "310 415 recenter 0 0 5",
                # Wait full 150 ticks (5.0s) for miscDev -> 0, then fire 2 laser prone shots on target!
                "428 428 clear_dots 0 0 5",
                "432 433 fire 0 0 5",
                "436 456 hold_aim 0 0 5",
                "458 459 fire 0 0 5",
                # Stand back up via Prone key (shows +10.56 get-up trap!) then Jump
                "476 476 prone_toggle 0 0 6",
                "484 502 recenter 0 0 6",
                "502 502 clear_dots 0 0 6",
                "506 506 jump 0 0 6",
                "508 545 phase 6 0 6",
            ],
        },
        "m249_bipod": {
            "title": "LMG FULL AUTO: UNDEPLOYED vs PRONE BIPOD DEPLOYED",
            "weapon": "M249 SAW ELCAN (900 RPM, Undeployed vs Deployed)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_support", "pr_usa_soldier3"),
            "weapon_slot": 0,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 430,
            "script": [
                "0 0 ads_toggle 0 0 1",
                "0 34 phase 1 0 1",
                # Phase 1: Standing Undeployed Full Auto (1.3s @ 900 RPM)
                f"35 74 hold_aim 90.0 {P} 1",
                "35 74 fire 0 0 1",
                f"76 92 recenter 90.0 {P} 1",
                "92 92 clear_dots 0 0 2",
                # Go prone + switch to slot 4 (deployed bipod!)
                "95 95 prone_toggle 0 0 2",
                "112 112 weapon 4 0 2",
                # Recenter pitch UP onto the 40m target chest while drawing & entering deployed ELCAN!
                "145 272 recenter 0 0 2",
                "190 190 ads_toggle 0 0 2",
                "276 276 clear_dots 0 0 2",
                # Phase 2: Prone Bipod Deployed sustained Full Auto dead-center on silhouette chest!
                "284 358 hold_aim 0 0 2",
                "284 358 fire 0 0 2",
                "360 430 recenter 0 0 2",
            ],
        },
        "pistol_m9": {
            "title": "SIDEARM: MASSIVE HIPFIRE vs 4.76x ADS SHRINK",
            "weapon": "Beretta M92FS (minDev 0.90, devModZoom 0.21)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_officer", "pr_usa_soldier6"),
            "weapon_slot": 2,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 225,
            "script": [
                "0 14 phase 1 0 1",
                # Phase 1: Hipfire (dev = 0.90 * 1.222 = 1.10!)
                f"15 72 hold_aim 90.0 {P} 1",
                "15 72 tap 14 2 1",
                f"74 96 recenter 90.0 {P} 1",
                "80 80 ads_toggle 0 0 2",
                "96 96 clear_dots 0 0 2",
                # Phase 2: ADS (devModZoom 0.21 -> 4.76x tighter, 0.42s fire reset!)
                f"100 190 hold_aim 90.0 {P} 2",
                "100 184 tap 14 2 2",
                "191 225 phase 2 0 2",
            ],
        },
        "shotgun_m590": {
            "title": "SHOTGUN: BASE CONE + 9-PELLET SUB-PROJECTILE SPREAD",
            "weapon": "Mossberg 590 Buckshot (9 Pellets, subProjectileDev = 1.0)",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,
            "unlock": 0,
            "kit_override": (2, "usa_specialist", "pr_usa_soldier4"),
            "weapon_slot": 4,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 215,
            "script": [
                "0 14 phase 1 0 1",
                # Phase 1: 2 Hipfire buckshot blasts
                f"15 76 hold_aim 90.0 {P} 1",
                "15 76 tap 32 2 1",
                f"78 106 recenter 90.0 {P} 1",
                "88 88 ads_toggle 0 0 2",
                "106 106 clear_dots 0 0 2",
                # Phase 2: 2 ADS buckshot blasts (tighter center cone, fixed subProjectileDev 1.0)
                f"114 184 hold_aim 90.0 {P} 2",
                "114 184 tap 36 2 2",
                "186 215 phase 2 0 2",
            ],
        },
        "minmax_tricks": {
            "title": "OVERLOOKED & MIN-MAX MECHANICS (LIVE ENGINE PROOF)",
            "weapon": "M4A1 ACOG 4x — Knife Prone-Swap, Crouch Get-Up, W+A Double Bloom & Free Tracking",
            "map": "test_bootcamp",
            "gamemode": "gpm_cq",
            "layer": 64,
            "team": 2,
            "kit": 2,   # usa_rifleman -> slot 1 Knife, slot 2 Shovel, slot 3 M4A1 ACOG!
            "unlock": 0,
            "weapon_slot": 0,
            "yaw": 90.0,
            "pitch": P,
            "total_ticks": 475,
            "script": [
                # Phase 1: TRICK #1 — Knife Prone-Swap Bypass!
                # Switch to slot 1 (knife) -> go Prone (miscDev=+10.56 hits KNIFE!) -> draw slot 3 (M4A1)
                "0 10 phase 1 0 1",
                "12 12 weapon 1 0 1",
                "32 32 prone_toggle 0 0 1",
                "46 46 weapon 3 0 1",
                # Wait for M4A1 draw (~2.7s = 82 ticks), pitch UP onto 40m target chest, then ADS -> miscDev = 0.000!
                "118 148 recenter 0 0 1",
                "134 134 ads_toggle 0 0 1",
                "154 155 fire 0 0 1",
                # Phase 2: TRICK #2 — Prone -> Crouch Get-Up (Ctrl) = ZERO miscDev Penalty!
                "166 166 clear_dots 0 0 2",
                "170 212 crouch_hold 0 0 2",
                "174 190 recenter 0 0 2",
                "196 197 fire 0 0 2",
                # Release crouch_hold at 205 -> stands up cleanly with ZERO miscDev penalty!
                # Phase 3: TRICK #3 — Pure Strafe (A) vs Diagonal (W+A = 2.24x faster bloom!)
                f"212 228 recenter 90.0 {P} 3",
                "226 226 clear_dots 0 0 3",
                # Pure strafe left for 25 ticks -> modest speedDev (~0.32)
                "230 254 strafe -1.0 0 3",
                "255 295 phase 3 0 3",
                # Diagonal forward + strafe right for 25 ticks -> 2.24x faster bloom (~0.72!)
                "296 320 forward 1.0 0 4",
                "296 320 strafe 1.0 0 4",
                "321 372 phase 4 0 4",
                # Phase 5: TRICK #4 — Free Smooth Tracking (|mouse| <= turnDevSub) vs Fast Flick!
                "373 384 recenter 0 0 5",
                "385 415 turn_rate 0.35 0.0 5",
                "416 424 turn_rate -0.90 0.0 5",
                "425 475 recenter 0 0 5",
            ],
        },
    }


SCENARIOS = _build_scenarios()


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
    # so solo shooting-range captures can spawn Officer (M92FS), Support (M249), Specialist (Mossberg 590), etc.
    for cfg_base in ("realityconfig_local", "realityconfig_private"):
        pyc_f = game_dst / f"{cfg_base}.pyc"
        if pyc_f.exists() or pyc_f.is_symlink():
            pyc_f.unlink()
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
            (game_dst / f"{cfg_base}.py").write_text(txt, encoding="utf-8")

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
        "import cq\n"
        "import game.realitytimer as rtimer\n"
        "\n"
        "_SPAWN_POS = (%.3f, %.3f, %.3f)\n"
        "_SPAWN_ROT = (%.3f, %.3f, %.3f)\n"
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
        "        _place_soldier(player)\n"
        "        rtimer.fireOnce(_place_soldier, 0.35, player)\n"
        "\n"
        "def _on_player_connect(player):\n"
        "    _unlock_all_kits_for_solo_range()\n"
        "\n"
        "def init():\n"
        "    cq.init()\n"
        "    _unlock_all_kits_for_solo_range()\n"
        "    rtimer.fireOnce(_unlock_all_kits_for_solo_range, 0.5)\n"
        "    host.registerHandler('PlayerConnect', _on_player_connect, 1)\n"
        "    host.registerHandler('PlayerSpawn', _on_player_spawn, 1)\n"
        "\n"
        "def deinit():\n"
        "    cq.deinit()\n"
    ) % (pos[0], pos[1], pos[2], rot[0], rot[1], rot[2], kit_cmd)
    (gm_dst / "gpm_cq.py").write_text(hook_py, encoding="utf-8")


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
) -> None:
    dst_dir.mkdir(parents=True, exist_ok=True)
    copy_names = {"PRBF2.exe", "PRBF2_w32ded.exe", "RendDX9.dll", "rhooks.dll"}
    skip_names = {"mods", "d3d9.dll", "temp", "pr_opti.dll", "pr_qol.dll"}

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

    (dst_dir / "temp").mkdir(exist_ok=True)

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
    skip_mod = {"settings"} | ({"python"} if server_port is not None else set())
    for item in pr_mod.iterdir():
        if item.name.lower() in skip_mod:
            continue
        _symlink_force(mod_dst / item.name, item)

    set_dst = mod_dst / "settings"
    if set_dst.is_symlink():
        set_dst.unlink()
    set_dst.mkdir(parents=True, exist_ok=True)
    for item in (pr_mod / "settings").iterdir():
        dst = set_dst / item.name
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
            _patch_ded_gpm_cq_spawn_hook(mod_dst, pr_mod, spawn_pos, spawn_rot, kit_override=kit_override)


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

    # Write tick script into out_dir
    script_path = out_dir / "script.txt"
    script_path.write_text("\n".join(spec["script"]) + "\n", encoding="utf-8")

    # Stage server with scenario's exact map & layer (e.g., layer 64 USA vs layer 16 Russia)
    prepare_isolated_dir(
        DED_DIR,
        pr_root,
        server_port=16567,
        map_name=spec["map"],
        gamemode=spec["gamemode"],
        layer=spec["layer"],
        kit_override=spec.get("kit_override"),
    )
    prepare_isolated_dir(CLI_DIR, pr_root)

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
        "-rc", "vbr", "-cq", "14", "-b:v", "0",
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
        timeout_s = max(75.0, spec["total_ticks"] / 30.0 + 55.0)
        while time.monotonic() - t1 < timeout_s:
            if cli.poll() is not None:
                break
            time.sleep(0.1)

        rc = cli.poll()
        trace_csv = out_dir / "deviation_trace.csv"
        shots_csv = out_dir / "deviation_shots.csv"
        n_frames = max(0, len(trace_csv.read_text().splitlines()) - 1) if trace_csv.is_file() else 0
        n_shots = max(0, len(shots_csv.read_text().splitlines()) - 1) if shots_csv.is_file() else 0
        print(f"[{name}] Client exited rc={rc} in {time.monotonic()-t1:.1f}s | frames={n_frames} shots={n_shots}", flush=True)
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
    ap = argparse.ArgumentParser(description="PR:BF2 live weapon deviation showcase harness")
    ap.add_argument("--pr-root", default=os.environ.get("PRBENCH_PR_ROOT", "/run/media/eon/ssd1/games/prbf2"))
    ap.add_argument("--out-root", default=str(BENCH_DIR / "results" / "deviation_showcase"))
    ap.add_argument("--scenarios", nargs="+", help="Specific scenario names to run")
    ap.add_argument("--all", action="store_true", help="Run all deviation showcase scenarios")
    ap.add_argument("--list", action="store_true", help="List available scenarios")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--no-overlay", action="store_true")
    args = ap.parse_args()

    if args.list:
        for k, v in SCENARIOS.items():
            print(f"  {k:15s} | {v['weapon']:46s} | {v['total_ticks']/30.0:4.1f}s | {v['title']}")
        return 0

    chosen = list(SCENARIOS.keys()) if args.all else (args.scenarios or [])
    if not chosen:
        ap.print_help()
        return 0
    for name in chosen:
        if name not in SCENARIOS:
            print(f"Unknown scenario: {name} (available: {', '.join(SCENARIOS)})", file=sys.stderr)
            return 2

    pr_root = Path(args.pr_root).expanduser().resolve()
    out_root = Path(args.out_root).expanduser().resolve()
    out_root.mkdir(parents=True, exist_ok=True)

    ns = argparse.Namespace(wine=None, wineserver=None, prefix=None, proton=None, compatdata=None)
    rt = prbench.resolve_runtime(ns)
    ensure_prefix_ready(rt, args.width, args.height)

    for name in chosen:
        ok = run_scenario(
            rt,
            pr_root,
            name,
            SCENARIOS[name],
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
