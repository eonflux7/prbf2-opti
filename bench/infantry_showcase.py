#!/usr/bin/env python3
"""Deterministic infantry interpolation/extrapolation test harness & hitbox debugger for PR:BF2.

Launches:
  1. Disposable retail PRBF2_w32ded.exe on UDP 16567 with measurement-only dbghelp.dll
     publishing authoritative live + lag-compensated 3D soldier hitboxes into hitbox_shm.bin.
  2. DeterministicUdpProxy (127.0.0.1:16568 -> 16567) with reproducible RTT / jitter / loss
     profiles, publishing live one-way C2S/S2C delays into hitbox_shm.bin.
  3. Scripted retail PRBF2.exe Actor client (320x240) running tick-locked infantry choreography
     (sprinting across open field, stopping/reversing, or creeping/peeking around a building corner).
  4. Retail PRBF2.exe Observer client (1280x720 @ 120fps) zoomed in with 4x ACOG, baking
     Client (Cyan) vs Server Lag-Comp (Red) vs Server Live (Yellow) 3D wireframe hitboxes
     directly into the captured video and logging per-frame centimeter error to CSV.
"""

from __future__ import annotations

import argparse
import csv
import heapq
import math
import mmap
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
sys.path.insert(0, str(BENCH_DIR))
import prbench  # noqa: E402

DED_DIR = BENCH_DIR / "runtime_inf_ded"
OBS_DIR = BENCH_DIR / "runtime_inf_obs"
ACT_DIR = BENCH_DIR / "runtime_inf_act"

HOOK_DLL = BENCH_DIR / "build" / "d3d9.dll"
SRV_HOOK_DLL = BENCH_DIR / "build" / "dbghelp_srv.dll"
OPTI_DLL = REPO_ROOT / "runtime" / "build" / "pr_opti.dll"
QOL_DLL = REPO_ROOT / "runtime" / "build" / "pr_qol.dll"

# Verified test_bootcamp scenarios (exact terrain y=25.00, verified staticmesh AABBs)
SCENARIOS = {
    "field_sprint": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer at shooting range facing +X with 4x ACOG (actor is 65m away, 18m IN FRONT of berm)
        "obs_pos": (-360.0, 25.05, 25.0),
        "obs_rot": (90.0, 0.0, 0.0),
        "obs_yaw": 90.0,
        "obs_pitch": 0.0,
        "obs_ads": 1,
        # Actor 65m downrange, 18m in front of range1 berm (-277.5), facing +Z (sprints Left->Right)
        "act_pos": (-295.0, 25.05, 20.5),
        "act_rot": (0.0, 0.0, 0.0),
        "act_yaw": 0.0,
        "act_pitch": 0.0,
        "frames": 720,  # 6.0s @ 120fps
    },
    "corner_creep": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer looking South along basebarracks #1 East wall toward SE corner (-477.4, 25.0, -200.36)
        "obs_pos": (-474.5, 25.05, -167.0),
        "obs_rot": (-175.0, 0.0, 0.0),
        "obs_yaw": -175.0,
        "obs_pitch": 0.0,
        "obs_ads": 1,
        # Actor tucked cleanly behind basebarracks #1 South wall; strafe right (+X) creeps past corner
        "act_pos": (-478.0, 25.05, -201.7),
        "act_rot": (0.0, 0.0, 0.0),
        "act_yaw": 0.0,
        "act_pitch": 0.0,
        "frames": 720,  # 6.0s @ 120fps
    },
    "closeup_stand": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer hipfire 3.1m away facing +X, pitched down 11deg to frame full head-to-boots height
        "obs_pos": (-360.0, 25.05, 25.0),
        "obs_rot": (90.0, 0.0, 0.0),
        "obs_yaw": 90.0,
        "obs_pitch": 11.0,
        "obs_ads": 0,
        # Actor standing still 3.1m away, angled 25deg off head-on for clear limb/torso silhouette
        "act_pos": (-356.9, 25.05, 25.0),
        "act_rot": (-115.0, 0.0, 0.0),
        "act_yaw": -115.0,
        "act_pitch": 0.0,
        "frames": 300,  # 2.5s @ 120fps (t=0..1.5s hipfire stand, t=1.5..2.5s enemy ADS stand)
    },
    "closeup_ads": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer ADS (4x ACOG) 12.5m away facing +X, pitched down 3.2deg for full head-to-boots inside scope
        "obs_pos": (-360.0, 25.05, 25.0),
        "obs_rot": (90.0, 0.0, 0.0),
        "obs_yaw": 90.0,
        "obs_pitch": 3.2,
        "obs_ads": 1,
        # Actor standing still 12.5m away, angled 25deg off head-on
        "act_pos": (-347.5, 25.05, 25.0),
        "act_rot": (-115.0, 0.0, 0.0),
        "act_yaw": -115.0,
        "act_pitch": 0.0,
        "frames": 300,  # 2.5s @ 120fps
    },
    "closeup_ads_front": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer ADS (4x ACOG) 12.5m away facing +X, pitched down 3.2deg
        "obs_pos": (-360.0, 25.05, 25.0),
        "obs_rot": (90.0, 0.0, 0.0),
        "obs_yaw": 90.0,
        "obs_pitch": 3.2,
        "obs_ads": 1,
        # Actor standing still 12.5m away looking STRAIGHT AT observer (-X => yaw=-90)
        "act_pos": (-347.5, 25.05, 25.0),
        "act_rot": (-90.0, 0.0, 0.0),
        "act_yaw": -90.0,
        "act_pitch": 0.0,
        "frames": 300,
    },
    "closeup_stand_front": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer hipfire 3.1m away facing +X, pitched down 11deg
        "obs_pos": (-360.0, 25.05, 25.0),
        "obs_rot": (90.0, 0.0, 0.0),
        "obs_yaw": 90.0,
        "obs_pitch": 11.0,
        "obs_ads": 0,
        # Actor standing still 3.1m away looking STRAIGHT AT observer (-X => yaw=-90)
        "act_pos": (-356.9, 25.05, 25.0),
        "act_rot": (-90.0, 0.0, 0.0),
        "act_yaw": -90.0,
        "act_pitch": 0.0,
        "frames": 300,
    },
    "closeup_strafe_ads": {
        "map": "test_bootcamp",
        "gamemode": "gpm_cq",
        "layer": 64,
        # Observer ADS (4x ACOG) 12.5m away facing +X
        "obs_pos": (-360.0, 25.05, 25.0),
        "obs_rot": (90.0, 0.0, 0.0),
        "obs_yaw": 90.0,
        "obs_pitch": 3.2,
        "obs_ads": 1,
        # Actor 12.5m away looking STRAIGHT AT observer (-X => yaw=-90), strafing left/right in ADS
        "act_pos": (-347.5, 25.05, 25.0),
        "act_rot": (-90.0, 0.0, 0.0),
        "act_yaw": -90.0,
        "act_pitch": 0.0,
        "frames": 200,
    },
}

# Deterministic network profiles (RTT ms, jitter amplitude ms, deterministic drop period packets)
NET_PROFILES = {
    "lan_0ms": {"rtt_ms": 0.0, "jitter_ms": 0.0, "drop_every": 0},
    "normal_70ms": {"rtt_ms": 70.0, "jitter_ms": 4.0, "drop_every": 0},
    "eu_80ms": {"rtt_ms": 80.0, "jitter_ms": 10.0, "drop_every": 0},
    "jitter_160ms": {"rtt_ms": 160.0, "jitter_ms": 45.0, "drop_every": 0},
    "loss_200ms": {"rtt_ms": 200.0, "jitter_ms": 55.0, "drop_every": 35},
}

# Offsets inside ServerHitboxShm (hitbox_shm.h):
#   +0x00 magic(u32), +0x04 version(u32), +0x08 seq(u32), +0x0C pad0(u32)
#   +0x10 proxySeq(u32), +0x14 proxyRttMs(f32), +0x18 proxyC2sMs(f32), +0x1C proxyS2cMs(f32)
#   +0x20 proxyJitterMs(f32), +0x24 proxyLossPct(f32), +0x28 proxyActive(u32), +0x2C proxyDropCount(u32)
SHM_PROXY_OFFSET = 0x10
SHM_MIN_SIZE = 16384


def _symlink_force(dst: Path, src: Path) -> None:
    if dst.is_symlink() and os.readlink(dst) == str(src):
        return
    if dst.exists() or dst.is_symlink():
        if dst.is_dir() and not dst.is_symlink():
            shutil.rmtree(dst)
        else:
            dst.unlink()
    dst.symlink_to(src)


def _patch_ded_dual_spawn_hook(
    mod_dst: Path,
    pr_mod: Path,
    obs_pos: tuple[float, float, float],
    obs_rot: tuple[float, float, float],
    act_pos: tuple[float, float, float],
    act_rot: tuple[float, float, float],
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
        if item.name.lower() == "gamemodes":
            continue
        _symlink_force(game_dst / item.name, item)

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

    hook_py = (
        "# Disposable infantry showcase gpm_cq.py (never touches retail install)\n"
        "import host\n"
        "import cq\n"
        "import game.realitytimer as rtimer\n"
        "\n"
        "_OBS_POS = (%.3f, %.3f, %.3f)\n"
        "_OBS_ROT = (%.3f, %.3f, %.3f)\n"
        "_ACT_POS = (%.3f, %.3f, %.3f)\n"
        "_ACT_ROT = (%.3f, %.3f, %.3f)\n"
        "\n"
        "def _place(player):\n"
        "    try:\n"
        "        name = player.getName()\n"
        "        body = player.getDefaultVehicle()\n"
        "        if body is None:\n"
        "            return\n"
        "        if 'PRActor' in name or '_1' in name or player.getTeam() == 1:\n"
        "            body.setPosition(_ACT_POS)\n"
        "            body.setRotation(_ACT_ROT)\n"
        "        else:\n"
        "            body.setPosition(_OBS_POS)\n"
        "            body.setRotation(_OBS_ROT)\n"
        "    except Exception:\n"
        "        pass\n"
        "\n"
        "def _on_player_spawn(player, soldier):\n"
        "    if not player.isAIPlayer():\n"
        "        _place(player)\n"
        "        rtimer.fireOnce(_place, 0.35, player)\n"
        "\n"
        "def init():\n"
        "    cq.init()\n"
        "    host.registerHandler('PlayerSpawn', _on_player_spawn, 1)\n"
        "\n"
        "def deinit():\n"
        "    cq.deinit()\n"
    ) % (
        obs_pos[0], obs_pos[1], obs_pos[2], obs_rot[0], obs_rot[1], obs_rot[2],
        act_pos[0], act_pos[1], act_pos[2], act_rot[0], act_rot[1], act_rot[2],
    )
    (gm_dst / "gpm_cq.py").write_text(hook_py, encoding="utf-8")


def prepare_isolated_dir(
    dst_dir: Path,
    pr_root: Path,
    *,
    is_server: bool,
    scenario: dict | None = None,
    server_port: int = 16567,
) -> None:
    dst_dir.mkdir(parents=True, exist_ok=True)
    copy_names = {"PRBF2.exe", "PRBF2_w32ded.exe", "RendDX9.dll", "rhooks.dll"}
    skip_names = {"mods", "d3d9.dll", "temp", "pr_opti.dll", "pr_qol.dll"}
    if is_server:
        skip_names.add("dbghelp.dll")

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

    if is_server:
        dst = dst_dir / "dbghelp.dll"
        if dst.exists() or dst.is_symlink():
            dst.unlink()
        shutil.copy2(SRV_HOOK_DLL, dst)
    else:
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
    skip_mod = {"settings"} | ({"python"} if is_server else set())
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

    if is_server and scenario is not None:
        (set_dst / "maplist.con").write_text(
            f'maplist.append "{scenario["map"]}" "{scenario["gamemode"]}" {scenario["layer"]}\n',
            encoding="utf-8",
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
        _patch_ded_dual_spawn_hook(
            mod_dst,
            pr_mod,
            scenario["obs_pos"],
            scenario["obs_rot"],
            scenario["act_pos"],
            scenario["act_rot"],
        )


class InfantryUdpProxy:
    """Deterministic RTT + sinusoidal/burst jitter + packet-loss UDP proxy writing live delays into SHM."""

    def __init__(
        self,
        listen_port: int,
        target_port: int,
        shm_path: Path,
        *,
        rtt_ms: float,
        jitter_ms: float,
        drop_every: int = 0,
    ) -> None:
        self.listen_port = listen_port
        self.target_port = target_port
        self.shm_path = shm_path
        self.rtt_ms = rtt_ms
        self.jitter_ms = jitter_ms
        self.drop_every = drop_every
        self._delay_active = False
        self._jitter_active = False
        self._t0 = 0.0
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self.c2s_count = 0
        self.s2c_count = 0
        self.drop_count = 0
        self._proxy_seq = 0

    def activate_delay(self) -> None:
        self._t0 = time.monotonic()
        self._delay_active = True
        print(f"[proxy] Activated RTT={self.rtt_ms:.0f}ms (jitter armed for go.flag)", flush=True)

    def activate_jitter(self) -> None:
        self._t0 = time.monotonic()
        self._jitter_active = True
        print(
            f"[proxy] Activated jitter=+/-{self.jitter_ms:.0f}ms drop_every={self.drop_every}",
            flush=True,
        )

    def _current_one_way_ms(self, is_s2c: bool) -> float:
        if not self._delay_active or self.rtt_ms <= 0.0:
            return 0.0
        base = self.rtt_ms * 0.5
        if not self._jitter_active or self.jitter_ms <= 0.0:
            return base
        t = time.monotonic() - self._t0
        # Deterministic composite jitter: slow route swell + periodic packet-bunching micro-burst
        phase = 0.0 if not is_s2c else 0.7
        slow = math.sin(2.0 * math.pi * t / 2.4 + phase) * (self.jitter_ms * 0.35)
        burst = max(0.0, math.sin(2.0 * math.pi * t / 1.15 + phase * 1.3)) ** 4 * (self.jitter_ms * 0.65)
        return max(5.0, base + slow + burst)

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=2.0)

    def _run(self) -> None:
        front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        front.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        front.bind(("127.0.0.1", self.listen_port))
        front.setblocking(False)

        back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        back.setblocking(False)

        shm_fp = open(self.shm_path, "r+b")
        shm_mm = mmap.mmap(shm_fp.fileno(), 0, access=mmap.ACCESS_WRITE)

        client_addr: tuple[str, int] | None = None
        queue: list[tuple[float, int, int, bytes]] = []
        seq = 0
        s2c_active_idx = 0
        last_shm_write = 0.0

        try:
            while not self._stop.is_set():
                now = time.monotonic()
                got_any = False

                c2s_ms = self._current_one_way_ms(False)
                s2c_ms = self._current_one_way_ms(True)

                if now - last_shm_write >= 0.005:
                    last_shm_write = now
                    self._proxy_seq += 1
                    loss_pct = (100.0 / self.drop_every) if (self._jitter_active and self.drop_every > 0) else 0.0
                    struct.pack_into(
                        "<IfffffII",
                        shm_mm,
                        SHM_PROXY_OFFSET,
                        self._proxy_seq,
                        float(c2s_ms + s2c_ms),
                        float(c2s_ms),
                        float(s2c_ms),
                        float(self.jitter_ms if self._jitter_active else 0.0),
                        float(loss_pct),
                        1 if self._delay_active else 0,
                        self.drop_count,
                    )

                for _ in range(32):
                    try:
                        data, addr = front.recvfrom(65535)
                        got_any = True
                        client_addr = addr
                        self.c2s_count += 1
                        if c2s_ms <= 0.0:
                            back.sendto(data, ("127.0.0.1", self.target_port))
                        else:
                            seq += 1
                            heapq.heappush(queue, (now + c2s_ms * 0.001, seq, 0, data))
                    except BlockingIOError:
                        break

                for _ in range(32):
                    try:
                        data, _ = back.recvfrom(65535)
                        got_any = True
                        if client_addr is not None:
                            self.s2c_count += 1
                            if self._jitter_active and self.drop_every > 0:
                                s2c_active_idx += 1
                                if (s2c_active_idx % self.drop_every) == 0:
                                    self.drop_count += 1
                                    continue
                            if s2c_ms <= 0.0:
                                front.sendto(data, client_addr)
                            else:
                                seq += 1
                                heapq.heappush(queue, (now + s2c_ms * 0.001, seq, 1, data))
                    except BlockingIOError:
                        break

                now = time.monotonic()
                while queue and queue[0][0] <= now:
                    _, _, direction, payload = heapq.heappop(queue)
                    if direction == 0:
                        back.sendto(payload, ("127.0.0.1", self.target_port))
                    elif client_addr is not None:
                        front.sendto(payload, client_addr)

                if not got_any:
                    time.sleep(0.001)
        finally:
            shm_mm.close()
            shm_fp.close()
            front.close()
            back.close()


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
        subprocess.run(
            rt.build_cmd(Path(reg_args[0]), reg_args[1:]),
            env=reg_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )


def summarize_trace(csv_path: Path, label: str) -> dict[str, float]:
    rows = []
    with open(csv_path, newline="", encoding="utf-8") as fp:
        for row in csv.DictReader(fp):
            rows.append(row)
    if not rows:
        print(f"[{label}] WARNING: empty trace {csv_path}")
        return {}

    def pct(vals: list[float], p: float) -> float:
        s = sorted(vals)
        idx = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
        return s[idx]

    head_errs = [float(r["err_head_cm"]) for r in rows]
    root_errs = [float(r["err_root_cm"]) for r in rows]
    lat_errs = [float(r["err_lateral_cm"]) for r in rows]
    abs_lat = [abs(x) for x in lat_errs]
    speeds = [float(r["target_speed_ms"]) for r in rows]
    moving_head = [float(r["err_head_cm"]) for r in rows if float(r["target_speed_ms"]) >= 1.0]
    stopped_head = [float(r["err_head_cm"]) for r in rows if float(r["target_speed_ms"]) < 0.35]

    n = len(rows)
    n_extrap = sum(1 for r in rows if int(r["pred_state"]) == 1)
    n_snap = sum(1 for r in rows if int(r["pred_state"]) == 0)
    n_interp = sum(1 for r in rows if int(r["pred_state"]) == 2)
    c_hits = sum(int(r["client_hit"]) for r in rows)
    both_hits = sum(1 for r in rows if int(r["client_hit"]) == 1 and int(r["server_hit"]) == 1)
    hit_agree = (100.0 * both_hits / c_hits) if c_hits > 0 else 0.0
    pose_match = 100.0 * sum(1 for r in rows if r["client_pose"] == r["srv_pose"]) / n

    summary = {
        "frames": n,
        "mean_head_cm": sum(head_errs) / n,
        "p95_head_cm": pct(head_errs, 95),
        "max_head_cm": max(head_errs),
        "mean_root_cm": sum(root_errs) / n,
        "mean_abs_lat_cm": sum(abs_lat) / n,
        "mean_signed_lat_cm": sum(lat_errs) / n,
        "moving_head_cm": (sum(moving_head) / len(moving_head)) if moving_head else 0.0,
        "stopped_head_cm": (sum(stopped_head) / len(stopped_head)) if stopped_head else 0.0,
        "interp_pct": 100.0 * n_interp / n,
        "extrap_pct": 100.0 * n_extrap / n,
        "snap_pct": 100.0 * n_snap / n,
        "hit_agree_pct": hit_agree,
        "pose_match_pct": pose_match,
        "max_speed_ms": max(speeds),
    }
    print(
        f"[{label}] frames={n} | HeadErr mean={summary['mean_head_cm']:.1f}cm p95={summary['p95_head_cm']:.1f}cm "
        f"max={summary['max_head_cm']:.1f}cm | Moving={summary['moving_head_cm']:.1f}cm "
        f"Stopped={summary['stopped_head_cm']:.1f}cm | SignedLat={summary['mean_signed_lat_cm']:+.1f}cm | "
        f"Mode I/E/S={summary['interp_pct']:.0f}%/{summary['extrap_pct']:.0f}%/{summary['snap_pct']:.0f}% | "
        f"AimHitReg={summary['hit_agree_pct']:.1f}% PoseMatch={summary['pose_match_pct']:.1f}%",
        flush=True,
    )
    return summary


def _seed_role_docs(base_docs: Path, dst_docs: Path, nick: str, width: int, height: int) -> None:
    """Create an isolated PR Documents dir with a distinct profile nick so two local clients
    never collide on profile name, Profile.con, or shader cache locks."""
    if dst_docs.exists():
        shutil.rmtree(dst_docs)
    shutil.copytree(base_docs, dst_docs)
    profile_con = (
        f'LocalProfile.setName "{nick}"\r\n'
        f'LocalProfile.setNick "{nick}"\r\n'
        'LocalProfile.setGamespyNick ""\r\n'
        'LocalProfile.setTotalPlayedTime 0\r\n'
        'LocalProfile.setNumTimesLoggedIn 1\r\n'
    )
    video_con = (
        f"VideoSettings.setResolution {width}x{height}@60Hz\r\n"
        "VideoSettings.setAntialiasing Off\r\n"
        "VideoSettings.setViewDistanceScale 1\r\n"
        "VideoSettings.setVideoOptionScheme 3\r\n"
    )
    for prof_con in dst_docs.rglob("Profile.con"):
        prof_con.write_text(profile_con, encoding="ascii")
    for vid_con in dst_docs.rglob("Video.con"):
        vid_con.write_text(video_con, encoding="ascii")


def run_single_capture(
    rt: prbench.WineRuntime,
    *,
    scenario_name: str,
    profile_name: str,
    label: str,
    qol_flags: str,
    out_dir: Path,
    video_out: Path,
    width: int,
    height: int,
    fps: int,
    frames_override: int | None,
    show_live: bool,
    record_video: bool,
    server_only: bool = False,
    color_by_mat: bool = False,
    show_enemy_cam: bool = False,
    hide_hud_box: bool = False,
) -> bool:
    sc = SCENARIOS[scenario_name]
    prof = NET_PROFILES[profile_name]
    total_frames = frames_override if frames_override is not None else sc["frames"]

    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    video_out.parent.mkdir(parents=True, exist_ok=True)

    # Pre-allocate shared memory file
    shm_path = out_dir / "hitbox_shm.bin"
    shm_path.write_bytes(b"\x00" * SHM_MIN_SIZE)
    shm_wine = prbench.to_wine_path(shm_path)

    # 1. Start headless PRBF2_w32ded.exe with dbghelp.dll server hitbox publisher
    senv = rt.base_env()
    senv["WINEDLLOVERRIDES"] = "dbghelp=n,b;winedbg.exe=d"
    senv["PRBENCH_HITBOX_SHM"] = shm_wine
    senv["PRBENCH_SRV_OUT_DIR"] = prbench.to_wine_path(out_dir)
    senv["PRBENCH_OBSERVER_NAME"] = "PRObserver"
    senv["PRBENCH_ACTOR_NAME"] = "PRActor"
    srv = subprocess.Popen(
        rt.build_cmd(DED_DIR / "PRBF2_w32ded.exe", ["+modPath", "mods/pr", "+noStatusMonitor", "1", "+dedicated", "1"]),
        cwd=str(DED_DIR),
        env=senv,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    proxy = InfantryUdpProxy(
        16568,
        16567,
        shm_path,
        rtt_ms=prof["rtt_ms"],
        jitter_ms=prof["jitter_ms"],
        drop_every=prof["drop_every"],
    )

    fifo_path = out_dir / "infantry_video.raw.fifo"
    ffmpeg_proc: subprocess.Popen[bytes] | None = None
    if record_video:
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

    obs: subprocess.Popen[bytes] | None = None
    act: subprocess.Popen[bytes] | None = None

    try:
        t0 = time.monotonic()
        if not wait_for_udp_port(16567, timeout=25.0):
            print(f"[{label}] Timed out waiting for PRBF2_w32ded.exe on :16567", flush=True)
            return False
        print(f"[{label}] Server ready on :16567 in {time.monotonic() - t0:.2f}s", flush=True)
        time.sleep(1.2)
        proxy.start()

        # 2. Launch Observer client (1280x720 @ 120fps) via proxy :16568 with isolated profile "PRObserver"
        obs_docs = out_dir / "docs_obs"
        _seed_role_docs(rt.user_docs_dir, obs_docs, "PRObserver", width, height)
        oenv = rt.base_env()
        oenv["WINEDLLOVERRIDES"] = "d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b;winedbg.exe=d"
        oenv["PRBENCH_DOCS_DIR"] = prbench.to_wine_path(obs_docs)
        oenv["PRBENCH_INFANTRY_SHOWCASE"] = "1"
        oenv["PRBENCH_INFANTRY_ROLE"] = "observer"
        oenv["PRBENCH_INF_SCENARIO"] = scenario_name
        oenv["PRBENCH_ACTOR_NAME"] = "PRActor"
        oenv["PRBENCH_INF_TEAM"] = "2"
        oenv["PRBENCH_INF_KIT"] = "2"  # usa_rifleman (M4A1 4x ACOG)
        oenv["PRBENCH_INF_SPAWN_GROUP"] = "1"
        oenv["PRBENCH_INF_YAW"] = str(sc["obs_yaw"])
        oenv["PRBENCH_INF_PITCH"] = str(sc["obs_pitch"])
        oenv["PRBENCH_INF_ADS"] = str(sc["obs_ads"])
        oenv["PRBENCH_INF_SHOW_LIVE"] = "1" if show_live else "0"
        oenv["PRBENCH_INF_DRAW_OVERLAY"] = "1"
        oenv["PRBENCH_INF_SERVER_ONLY"] = "1" if server_only else "0"
        oenv["PRBENCH_INF_COLOR_BY_MAT"] = "1" if color_by_mat else "0"
        oenv["PRBENCH_INF_SHOW_ENEMY_CAM"] = "1" if show_enemy_cam else "0"
        oenv["PRBENCH_INF_HIDE_HUD_BOX"] = "1" if hide_hud_box else "0"
        oenv["PRBENCH_INF_FRAMES"] = str(total_frames)
        oenv["PRBENCH_HITBOX_SHM"] = shm_wine
        oenv["PRBENCH_OUT_DIR"] = prbench.to_wine_path(out_dir)
        oenv["PRBENCH_LABEL"] = f"{label} ({profile_name})"
        oenv["PRBENCH_AUTO_JOIN"] = "1"
        oenv["PRBENCH_AUTO_RECORD"] = "0"
        oenv["PRBENCH_MIN_3D_DC"] = "100"
        oenv["PRBENCH_OVERLAY"] = "0"
        oenv["PRBENCH_HIDE_HUD"] = "1"
        oenv["PRBENCH_HIDE_CURSOR"] = "1"
        if record_video:
            oenv["PRBENCH_VIDEO_OUT"] = prbench.to_wine_path(fifo_path)
        oenv["PRBENCH_OPT_DLL"] = prbench.to_wine_path(OBS_DIR / "pr_opti.dll")
        oenv["PRBENCH_QOL_DLL"] = prbench.to_wine_path(OBS_DIR / "pr_qol.dll")
        oenv["PR_QOL_FLAGS"] = (
            f"fps_cap_game={fps};fps_cap_unfocused={fps};raw_input=1;"
            f"status_overlay=0;check_updates=0;{qol_flags}"
        )
        oenv["PR_OPTI_FLAGS"] = "status_overlay=0;check_updates=0"

        obs = subprocess.Popen(
            rt.build_cmd(
                OBS_DIR / "PRBF2.exe",
                [
                    "+modPath", "mods/pr", "+multi", "1", "+restart", "1",
                    "+fullscreen", "0", "+szx", str(width), "+szy", str(height),
                    "+joinServer", "127.0.0.1", "+port", "16568",
                    "+playerName", "PRObserver",
                ],
            ),
            cwd=str(OBS_DIR),
            env=oenv,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        # 3. Launch lightweight Actor client (640x480 @ 60fps, own docs dir "PRActor" + pr_opti for fast load)
        time.sleep(1.5)
        act_docs = out_dir / "docs_act"
        _seed_role_docs(rt.user_docs_dir, act_docs, "PRActor", 640, 480)
        aenv = rt.base_env()
        aenv["WINEDLLOVERRIDES"] = "d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b;winedbg.exe=d"
        aenv["PRBENCH_DOCS_DIR"] = prbench.to_wine_path(act_docs)
        aenv["PRBENCH_INFANTRY_SHOWCASE"] = "1"
        aenv["PRBENCH_INFANTRY_ROLE"] = "actor"
        aenv["PRBENCH_INF_SCENARIO"] = scenario_name
        aenv["PRBENCH_INF_TEAM"] = "1"  # Opposing team for clear silhouette & no friendly nametag
        aenv["PRBENCH_INF_KIT"] = "2"
        aenv["PRBENCH_INF_SPAWN_GROUP"] = "1"
        aenv["PRBENCH_INF_YAW"] = str(sc["act_yaw"])
        aenv["PRBENCH_INF_PITCH"] = str(sc["act_pitch"])
        aenv["PRBENCH_INF_ADS"] = "0"
        aenv["PRBENCH_INF_DRAW_OVERLAY"] = "0"
        aenv["PRBENCH_OUT_DIR"] = prbench.to_wine_path(out_dir)
        aenv["PRBENCH_LABEL"] = "actor"
        aenv["PRBENCH_AUTO_JOIN"] = "1"
        aenv["PRBENCH_AUTO_RECORD"] = "0"
        aenv["PRBENCH_MIN_3D_DC"] = "50"
        aenv["PRBENCH_OVERLAY"] = "0"
        aenv["PRBENCH_HIDE_HUD"] = "1"
        aenv["PRBENCH_HIDE_CURSOR"] = "1"
        aenv["PRBENCH_OPT_DLL"] = prbench.to_wine_path(ACT_DIR / "pr_opti.dll")
        aenv["PRBENCH_QOL_DLL"] = prbench.to_wine_path(ACT_DIR / "pr_qol.dll")
        aenv["PR_OPTI_FLAGS"] = "status_overlay=0;check_updates=0"
        aenv["PR_QOL_FLAGS"] = "fps_cap_game=60;fps_cap_unfocused=60;raw_input=0;status_overlay=0;check_updates=0"

        act = subprocess.Popen(
            rt.build_cmd(
                ACT_DIR / "PRBF2.exe",
                [
                    "+modPath", "mods/pr", "+multi", "1", "+restart", "1",
                    "+fullscreen", "0", "+szx", "640", "+szy", "480",
                    "+joinServer", "127.0.0.1", "+port", "16567",
                    "+playerName", "PRActor",
                ],
            ),
            cwd=str(ACT_DIR),
            env=aenv,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        obs_ready = out_dir / "observer_ready.flag"
        act_ready = out_dir / "actor_ready.flag"
        go_flag = out_dir / "go.flag"

        t1 = time.monotonic()
        delay_started = False
        delay_started_at = 0.0
        go_written = False
        last_log = -5.0

        while time.monotonic() - t1 < 120.0:
            if obs.poll() is not None:
                break
            dt = time.monotonic() - t1

            if not delay_started and obs_ready.is_file() and act_ready.is_file():
                proxy.activate_delay()
                delay_started = True
                delay_started_at = time.monotonic()
                print(f"[{label}] Both Observer & Actor ready at t={dt:.1f}s; settling RTT for 2.5s...", flush=True)

            if delay_started and not go_written:
                # Let server's 32-sample ping filter & client clock settle cleanly before starting movement
                settle_wait = 0.5 if prof["rtt_ms"] <= 0.0 else 3.0
                if time.monotonic() - delay_started_at >= settle_wait:
                    proxy.activate_jitter()
                    go_flag.write_text("go\n", encoding="utf-8")
                    go_written = True
                    print(f"[{label}] Wrote go.flag at t={dt:.1f}s — recording {total_frames} frames!", flush=True)

            if dt >= 75.0 and not delay_started:
                print(
                    f"[{label}] ABORT: timeout waiting for ready flags "
                    f"(obs={obs_ready.is_file()} act={act_ready.is_file()} c2s={proxy.c2s_count} s2c={proxy.s2c_count})",
                    flush=True,
                )
                break

            if dt - last_log >= 5.0:
                last_log = dt
                print(
                    f"[{label}] t={dt:.1f}s obs_rdy={obs_ready.is_file()} act_rdy={act_ready.is_file()} "
                    f"go={go_written} c2s={proxy.c2s_count} s2c={proxy.s2c_count} drops={proxy.drop_count}",
                    flush=True,
                )
            time.sleep(0.015)

        rc = obs.poll()
        print(f"[{label}] Observer exited rc={rc} c2s={proxy.c2s_count} s2c={proxy.s2c_count} drops={proxy.drop_count}", flush=True)
        ok = (rc == 0) and (out_dir / "infantry_trace.csv").is_file()
        if ok:
            summarize_trace(out_dir / "infantry_trace.csv", label)
        return ok
    finally:
        proxy.stop()
        for p in (obs, act, srv):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    p.kill()
        if ffmpeg_proc is not None:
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
    ap = argparse.ArgumentParser(description="Deterministic PR:BF2 infantry interpolation & hitbox showcase harness")
    ap.add_argument("--pr-root", default=os.environ.get("PRBENCH_PR_ROOT", "/run/media/eon/ssd1/games/prbf2"))
    ap.add_argument("--scenario", choices=sorted(SCENARIOS.keys()), default="field_sprint")
    ap.add_argument("--profile", choices=sorted(NET_PROFILES.keys()), default="jitter_160ms")
    ap.add_argument("--label", default="stock")
    ap.add_argument("--qol-flags", default="fix_remote_soldier_interp=0;net_interp_fix=0")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--fps", type=int, default=120)
    ap.add_argument("--frames", type=int, default=None)
    ap.add_argument("--no-live-hitbox", action="store_true", help="Hide dim yellow un-rewound server hitbox")
    ap.add_argument("--server-only", action="store_true", help="Draw only the authoritative server hitbox")
    ap.add_argument("--color-by-mat", action="store_true", help="Color server capsules by PR damage material zone")
    ap.add_argument("--show-enemy-cam", action="store_true", help="Draw exact server enemy 1P camera height line & sightline")
    ap.add_argument("--hide-hud-box", action="store_true", help="Hide top-left telemetry HUD box for clean screenshots")
    ap.add_argument("--no-video", action="store_true", help="Skip ffmpeg capture (faster CSV-only run)")
    ap.add_argument("--compare-pair", action="store_true", help="Run Stock vs PR QoL pair for the selected scenario & profile")
    ap.add_argument("--qol-test-flags", default="fix_remote_soldier_interp=1;net_interp_fix=1;interp_ms=100;extrap_ms=120;soldier_interp_mode=2")
    ap.add_argument("--out-root", default=str(BENCH_DIR / "results" / "infantry_showcase"))
    args = ap.parse_args()

    pr_root = Path(args.pr_root).expanduser().resolve()
    out_root = Path(args.out_root).expanduser().resolve()
    sc = SCENARIOS[args.scenario]

    prepare_isolated_dir(DED_DIR, pr_root, is_server=True, scenario=sc)
    prepare_isolated_dir(OBS_DIR, pr_root, is_server=False)
    prepare_isolated_dir(ACT_DIR, pr_root, is_server=False)

    ns = argparse.Namespace(wine=None, wineserver=None, prefix=None, proton=None, compatdata=None)
    rt = prbench.resolve_runtime(ns)
    ensure_prefix_ready(rt, args.width, args.height)

    runs: list[tuple[str, str]]
    if args.compare_pair:
        runs = [
            (f"{args.scenario}_{args.profile}_stock", "fix_remote_soldier_interp=0;net_interp_fix=0"),
            (f"{args.scenario}_{args.profile}_qol", args.qol_test_flags),
        ]
    else:
        runs = [(args.label, args.qol_flags)]

    for run_label, flags in runs:
        run_dir = out_root / run_label
        vid_out = out_root / f"{run_label}.mp4"
        ok = run_single_capture(
            rt,
            scenario_name=args.scenario,
            profile_name=args.profile,
            label=run_label,
            qol_flags=flags,
            out_dir=run_dir,
            video_out=vid_out,
            width=args.width,
            height=args.height,
            fps=args.fps,
            frames_override=args.frames,
            show_live=not args.no_live_hitbox,
            record_video=not args.no_video,
            server_only=args.server_only,
            color_by_mat=args.color_by_mat,
            show_enemy_cam=args.show_enemy_cam,
            hide_hud_box=args.hide_hud_box,
        )
        for log_name in ("srv_hitbox.log", "infantry_showcase.log", "actor_showcase.log"):
            lf = run_dir / log_name
            if lf.is_file():
                print(f"=== {run_label}/{log_name} ===")
                print(lf.read_text(errors="ignore").rstrip())
        if not ok:
            print(f"[{run_label}] FAILED", flush=True)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
