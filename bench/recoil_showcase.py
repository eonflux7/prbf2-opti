#!/usr/bin/env python3
"""Automated Option-1 high-ping recoil showcase harness for PR:BF2 (v1.9.0.1).

Spins up a local headless retail PR dedicated server (PRBF2_w32ded.exe) on UDP 16567,
places a deterministic Python UDP latency+jitter proxy on 127.0.0.1:16568 -> 16567,
and connects a retail PRBF2.exe client via +joinServer 127.0.0.1 +port 16568.

All staging is 100% non-destructive (symlinks + local copies under bench/runtime_ded
and bench/runtime_showcase; never mutates PRBENCH_PR_ROOT).
"""

from __future__ import annotations

import argparse
import heapq
import math
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
sys.path.insert(0, str(BENCH_DIR))
import prbench  # noqa: E402

DED_DIR = BENCH_DIR / "runtime_ded"
CLI_DIR = BENCH_DIR / "runtime_showcase"
HOOK_DLL = BENCH_DIR / "build" / "d3d9.dll"
OPTI_DLL = REPO_ROOT / "runtime" / "build" / "pr_opti.dll"
QOL_DLL = REPO_ROOT / "runtime" / "build" / "pr_qol.dll"

# test_bootcamp shooting range: 40m clear lane directly facing fixed target at (-283.8, 25.0, 24.7)
DEFAULT_SPAWN_POS = (-324.0, 25.05, 24.7)
DEFAULT_SPAWN_ROT = (90.0, 0.0, 0.0)


def _patch_ded_gpm_cq_spawn_hook(mod_dst: Path, pr_mod: Path, pos: tuple[float, float, float], rot: tuple[float, float, float]) -> None:
    """Copy python/game/gamemodes/gpm_cq.py locally in disposable DED_DIR and add a deterministic
    PlayerSpawn placement hook so every run spawns on the exact same firing lane & angle."""
    py_dst = mod_dst / "python"
    if py_dst.is_symlink():
        py_dst.unlink()
    py_dst.mkdir(parents=True, exist_ok=True)
    pr_py = pr_mod / "python"
    for item in pr_py.iterdir():
        if item.name.lower() == "game":
            continue
        dst = py_dst / item.name
        if not dst.is_symlink() or os.readlink(dst) != str(item):
            if dst.exists() or dst.is_symlink():
                if dst.is_dir() and not dst.is_symlink():
                    shutil.rmtree(dst)
                else:
                    dst.unlink()
            dst.symlink_to(item)

    game_dst = py_dst / "game"
    if game_dst.is_symlink():
        game_dst.unlink()
    game_dst.mkdir(parents=True, exist_ok=True)
    pr_game = pr_py / "game"
    for item in pr_game.iterdir():
        if item.name.lower() == "gamemodes":
            continue
        dst = game_dst / item.name
        if not dst.is_symlink() or os.readlink(dst) != str(item):
            if dst.exists() or dst.is_symlink():
                if dst.is_dir() and not dst.is_symlink():
                    shutil.rmtree(dst)
                else:
                    dst.unlink()
            dst.symlink_to(item)

    gm_dst = game_dst / "gamemodes"
    if gm_dst.is_symlink():
        gm_dst.unlink()
    gm_dst.mkdir(parents=True, exist_ok=True)
    pr_gm = pr_game / "gamemodes"
    for item in pr_gm.iterdir():
        if item.name.lower() in {"gpm_cq.py", "gpm_cq.pyc"}:
            continue
        dst = gm_dst / item.name
        if not dst.is_symlink() or os.readlink(dst) != str(item):
            if dst.exists() or dst.is_symlink():
                if dst.is_dir() and not dst.is_symlink():
                    shutil.rmtree(dst)
                else:
                    dst.unlink()
            dst.symlink_to(item)

    # Remove any stale compiled bytecode
    pyc = gm_dst / "gpm_cq.pyc"
    if pyc.exists() or pyc.is_symlink():
        pyc.unlink()

    hook_py = (
        "# Local showcase disposable gpm_cq.py (never touches retail install)\n"
        "import host\n"
        "import cq\n"
        "import game.realitytimer as rtimer\n"
        "\n"
        "_SPAWN_POS = (%.3f, %.3f, %.3f)\n"
        "_SPAWN_ROT = (%.3f, %.3f, %.3f)\n"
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
        "def init():\n"
        "    cq.init()\n"
        "    host.registerHandler('PlayerSpawn', _on_player_spawn, 1)\n"
        "\n"
        "def deinit():\n"
        "    cq.deinit()\n"
    ) % (pos[0], pos[1], pos[2], rot[0], rot[1], rot[2])
    (gm_dst / "gpm_cq.py").write_text(hook_py, encoding="utf-8")


def prepare_isolated_dir(
    dst_dir: Path,
    pr_root: Path,
    *,
    server_port: int | None = None,
    map_name: str = "test_bootcamp",
    gamemode: str = "gpm_cq",
    layer: int = 128,
    spawn_pos: tuple[float, float, float] = DEFAULT_SPAWN_POS,
    spawn_rot: tuple[float, float, float] = DEFAULT_SPAWN_ROT,
) -> None:
    """Create a read-only symlink mirror of pr_root with local binaries & writable settings/."""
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
            if not dst.is_symlink() or os.readlink(dst) != str(item):
                if dst.exists() or dst.is_symlink():
                    if dst.is_dir() and not dst.is_symlink():
                        shutil.rmtree(dst)
                    else:
                        dst.unlink()
                dst.symlink_to(item)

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
        sib_dst = mod_root / sib.name
        if not sib_dst.is_symlink() or os.readlink(sib_dst) != str(sib):
            if sib_dst.exists() or sib_dst.is_symlink():
                if sib_dst.is_dir() and not sib_dst.is_symlink():
                    shutil.rmtree(sib_dst)
                else:
                    sib_dst.unlink()
            sib_dst.symlink_to(sib)

    mod_dst = mod_root / "pr"
    mod_dst.mkdir(parents=True, exist_ok=True)
    pr_mod = pr_root / "mods" / "pr"
    skip_mod = {"settings"} | ({"python"} if server_port is not None else set())
    for item in pr_mod.iterdir():
        if item.name.lower() in skip_mod:
            continue
        dst = mod_dst / item.name
        if not dst.is_symlink() or os.readlink(dst) != str(item):
            if dst.exists() or dst.is_symlink():
                if dst.is_dir() and not dst.is_symlink():
                    shutil.rmtree(dst)
                else:
                    dst.unlink()
            dst.symlink_to(item)

    set_dst = mod_dst / "settings"
    if set_dst.is_symlink():
        set_dst.unlink()
    set_dst.mkdir(parents=True, exist_ok=True)
    for item in (pr_mod / "settings").iterdir():
        dst = set_dst / item.name
        if item.is_file():
            shutil.copy2(item, dst)
        elif item.is_dir():
            if not dst.is_symlink():
                if dst.exists():
                    shutil.rmtree(dst)
                dst.symlink_to(item)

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
        (set_dst / "serversettings.con").write_text(ss, encoding="utf-8")
        if gamemode == "gpm_cq":
            _patch_ded_gpm_cq_spawn_hook(mod_dst, pr_mod, spawn_pos, spawn_rot)


class DeterministicUdpProxy:
    """Loopback UDP proxy injecting deterministic RTT + jitter once activated."""

    def __init__(
        self,
        listen_port: int,
        target_port: int,
        rtt_ms: float = 210.0,
        jitter_ms: float = 85.0,
        shot_cycle_sec: float = 22.0 / 30.0,
        verbose: bool = False,
    ) -> None:
        self.listen_port = listen_port
        self.target_port = target_port
        self.rtt_ms = rtt_ms
        self.jitter_ms = jitter_ms
        self.shot_cycle_sec = max(0.25, shot_cycle_sec)
        self.verbose = verbose
        self._delay_active = False
        self._jitter_active = False
        self._delay_t0 = 0.0
        self._jitter_t0 = 0.0
        self._delay_pkt_c2s = 0
        self._delay_pkt_s2c = 0
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self.c2s_count = 0
        self.s2c_count = 0

    def activate_delay(self) -> None:
        """Start base RTT right after spawn/ADS so client clock settles cleanly."""
        self._delay_t0 = time.monotonic()
        self._delay_pkt_c2s = 0
        self._delay_pkt_s2c = 0
        self._delay_active = True
        print(f"[proxy] Activated base RTT={self.rtt_ms:.0f}ms (jitter armed for preroll)", flush=True)

    def activate_jitter(self) -> None:
        """Phase-lock periodic jitter swells to the exact shot cadence (1 swell per shot)."""
        self._jitter_t0 = time.monotonic()
        self._jitter_active = True
        print(f"[proxy] Activated shot-synced jitter: +/-{self.jitter_ms:.0f}ms (period={self.shot_cycle_sec*1000:.0f}ms)", flush=True)

    def _one_way_delay_sec(self, is_s2c: bool) -> float:
        if not self._delay_active or self.rtt_ms <= 0.0:
            return 0.0
        if is_s2c:
            self._delay_pkt_s2c += 1
        else:
            self._delay_pkt_c2s += 1
        base = (self.rtt_ms * 0.5) / 1000.0
        if not self._jitter_active or self.jitter_ms <= 0.0:
            return base
        # Realistic 2-step bufferbloat / congested-route latency ramp synchronized to the 2 shots:
        # BF2's client clock ratchets up quickly on each new RTT peak and decays slowly, so stepping
        # base -> base + jitter (after Shot #1) -> base + 2.1*jitter (after Shot #2) triggers a
        # fresh 1-2 tick client clock shift (and server reconcile) cleanly on BOTH Shot #1 and Shot #2.
        t = time.monotonic() - self._jitter_t0
        # PreRoll starts 10 ticks (~333ms) before Shot #1; Shot #2 is +shot_cycle_sec (~733ms) later.
        # Shot #1 fires at t~0.37s; Shot #2 fires at t~1.10s.
        if t < 0.36:
            swell_mult = 0.0
        elif t < 0.36 + self.shot_cycle_sec:
            swell_mult = 1.0
        else:
            swell_mult = 2.15
        swell = swell_mult * (self.jitter_ms * 0.5 / 1000.0)
        return max(0.015, base + swell)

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

        client_addr: tuple[str, int] | None = None
        queue: list[tuple[float, int, int, bytes]] = []
        seq = 0

        try:
            while not self._stop.is_set():
                now = time.monotonic()
                got_any = False

                for _ in range(32):
                    try:
                        data, addr = front.recvfrom(65535)
                        got_any = True
                        client_addr = addr
                        self.c2s_count += 1
                        if self.verbose and self.c2s_count <= 4:
                            print(f"[proxy] C2S #{self.c2s_count} len={len(data)} hdr={data[:10].hex()}", flush=True)
                        delay = self._one_way_delay_sec(False)
                        if delay <= 0.0:
                            back.sendto(data, ("127.0.0.1", self.target_port))
                        else:
                            seq += 1
                            heapq.heappush(queue, (now + delay, seq, 0, data))
                    except BlockingIOError:
                        break

                for _ in range(32):
                    try:
                        data, _ = back.recvfrom(65535)
                        got_any = True
                        if client_addr is not None:
                            self.s2c_count += 1
                            if self.verbose and self.s2c_count <= 4:
                                print(f"[proxy] S2C #{self.s2c_count} len={len(data)} hdr={data[:10].hex()}", flush=True)
                            delay = self._one_way_delay_sec(True)
                            if delay <= 0.0:
                                front.sendto(data, client_addr)
                            else:
                                seq += 1
                                heapq.heappush(queue, (now + delay, seq, 1, data))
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
    # Ensure Wine crash dialog is off and PR LAN key exists in isolated bench prefix
    reg_env = rt.base_env()
    for reg_args in [
        ["reg", "add", r"HKCU\Software\Wine\WineDbg", "/v", "ShowCrashDialog", "/t", "REG_DWORD", "/d", "0", "/f"],
        ["reg", "add", r"HKLM\SOFTWARE\Project Reality\Project Reality: BF2\Key", "/ve", "/t", "REG_SZ", "/d", "M1000AAAA1111BBBB2222CCCC", "/f", "/reg:32"],
        ["reg", "add", r"HKLM\SOFTWARE\Project Reality\Project Reality: BF2", "/v", "Key", "/t", "REG_SZ", "/d", "M1000AAAA1111BBBB2222CCCC", "/f", "/reg:32"],
    ]:
        subprocess.run(rt.build_cmd(Path(reg_args[0]), reg_args[1:]), env=reg_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def run_single_capture(
    rt: prbench.WineRuntime,
    *,
    label: str,
    qol_flags: str,
    out_dir: Path,
    video_out: Path,
    width: int,
    height: int,
    fps: int,
    rtt_ms: float,
    jitter_ms: float,
    shots: int,
    off_ticks: int,
    fire_input_idx: int,
    team: int,
    spawn_group: int,
    hide_hud: bool,
) -> bool:
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    video_out.parent.mkdir(parents=True, exist_ok=True)

    # Fresh headless PRBF2_w32ded.exe per run for identical initial server state
    senv = rt.base_env()
    senv["WINEDLLOVERRIDES"] = "winedbg.exe=d"
    srv = subprocess.Popen(
        rt.build_cmd(DED_DIR / "PRBF2_w32ded.exe", ["+modPath", "mods/pr", "+noStatusMonitor", "1", "+dedicated", "1"]),
        cwd=str(DED_DIR), env=senv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    shot_cycle_sec = (2 + off_ticks) / 30.0
    proxy = DeterministicUdpProxy(
        16568, 16567,
        rtt_ms=rtt_ms,
        jitter_ms=jitter_ms,
        shot_cycle_sec=shot_cycle_sec,
        verbose=False,
    )
    fifo_path = out_dir / "recoil_video.raw.fifo"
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
            print(f"[{label}] Timed out waiting for PRBF2_w32ded.exe on :16567", flush=True)
            return False
        print(f"[{label}] Server ready on :16567 in {time.monotonic()-t0:.2f}s", flush=True)
        time.sleep(1.5)
        proxy.start()

        cenv = rt.base_env()
        cenv["WINEDLLOVERRIDES"] = "d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b;winedbg.exe=d"
        cenv["PRBENCH_RECOIL_SHOWCASE"] = "1"
        cenv["PRBENCH_SHOWCASE_TEAM"] = str(team)
        cenv["PRBENCH_SHOWCASE_SPAWN_GROUP"] = str(spawn_group)
        cenv["PRBENCH_SHOWCASE_SHOTS"] = str(shots)
        cenv["PRBENCH_SHOWCASE_OFF_TICKS"] = str(off_ticks)
        cenv["PRBENCH_SHOWCASE_FIRE_INPUT_IDX"] = str(fire_input_idx)
        cenv["PRBENCH_OUT_DIR"] = prbench.to_wine_path(out_dir)
        cenv["PRBENCH_LABEL"] = label
        cenv["PRBENCH_AUTO_JOIN"] = "1"
        cenv["PRBENCH_AUTO_RECORD"] = "0"
        cenv["PRBENCH_MIN_3D_DC"] = "120"
        cenv["PRBENCH_OVERLAY"] = "0"
        cenv["PRBENCH_HIDE_HUD"] = "1" if hide_hud else "0"
        cenv["PRBENCH_HIDE_CURSOR"] = "1"
        cenv["PRBENCH_VIDEO_OUT"] = prbench.to_wine_path(fifo_path)
        cenv["PRBENCH_OPT_DLL"] = prbench.to_wine_path(CLI_DIR / "pr_opti.dll")
        cenv["PRBENCH_QOL_DLL"] = prbench.to_wine_path(CLI_DIR / "pr_qol.dll")
        cenv["PR_QOL_FLAGS"] = f"fps_cap_game={fps};fps_cap_unfocused={fps};raw_input=1;status_overlay=0;check_updates=0;{qol_flags}"
        cenv["PR_OPTI_FLAGS"] = "status_overlay=0;check_updates=0"

        cli = subprocess.Popen(
            rt.build_cmd(
                CLI_DIR / "PRBF2.exe",
                [
                    "+modPath", "mods/pr", "+multi", "1", "+restart", "1",
                    "+fullscreen", "0", "+szx", str(width), "+szy", str(height),
                    "+joinServer", "127.0.0.1", "+port", "16568",
                    "+playerName", "PRShowcase",
                ],
            ),
            cwd=str(CLI_DIR), env=cenv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

        spawn_flag = out_dir / "spawned.flag"
        preroll_flag = out_dir / "preroll.flag"
        t1 = time.monotonic()
        delay_started = False
        jitter_started = False
        last_log = -5.0
        while time.monotonic() - t1 < 90.0:
            if cli.poll() is not None:
                break
            dt = time.monotonic() - t1
            if not delay_started and spawn_flag.is_file():
                proxy.activate_delay()
                delay_started = True
            if not jitter_started and preroll_flag.is_file():
                proxy.activate_jitter()
                jitter_started = True
            if dt >= 10.0 and proxy.s2c_count < 5:
                print(f"[{label}] ABORT: handshake stalled (c2s={proxy.c2s_count} s2c={proxy.s2c_count})", flush=True)
                break
            if dt >= 40.0 and not delay_started:
                print(f"[{label}] ABORT: did not spawn within 40s", flush=True)
                break
            if dt - last_log >= 5.0:
                last_log = dt
                print(f"[{label}] t={dt:.1f}s c2s={proxy.c2s_count} s2c={proxy.s2c_count} delay={'ON' if delay_started else 'off'}", flush=True)
            time.sleep(0.01)

        rc = cli.poll()
        print(f"[{label}] Client exited rc={rc} c2s={proxy.c2s_count} s2c={proxy.s2c_count}", flush=True)
        return rc == 0 and (out_dir / "recoil_trace.csv").is_file()
    finally:
        proxy.stop()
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
    ap = argparse.ArgumentParser(description="PR:BF2 high-ping recoil showcase harness")
    ap.add_argument("--pr-root", default=os.environ.get("PRBENCH_PR_ROOT", "/run/media/eon/ssd1/games/prbf2"))
    ap.add_argument("--map", default="test_bootcamp")
    ap.add_argument("--gamemode", default="gpm_cq")
    ap.add_argument("--layer", type=int, default=64)
    ap.add_argument("--team", type=int, default=2)
    ap.add_argument("--spawn-group", type=int, default=1)
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--fps", type=int, default=120)
    ap.add_argument("--rtt-ms", type=float, default=180.0)
    ap.add_argument("--jitter-ms", type=float, default=85.0)
    ap.add_argument("--shots", type=int, default=2)
    ap.add_argument("--off-ticks", type=int, default=20)
    ap.add_argument("--fire-input-idx", type=int, default=270)
    ap.add_argument("--hide-hud", action="store_true")
    ap.add_argument("--single-test", action="store_true", help="Run a single Stock capture to verify spawn/ADS/burst")
    ap.add_argument("--capture-pair", action="store_true", help="Capture Stock (OFF) + PR QoL (Layer 1+2) pair")
    ap.add_argument("--render", action="store_true", help="Render 1080p60 side-by-side slow-motion showcase video")
    ap.add_argument("--video-out", default=str(BENCH_DIR / "videos" / "prbf2_recoil_fix_showcase_1080p60.mp4"))
    ap.add_argument("--out-root", default=str(BENCH_DIR / "results" / "recoil_showcase"))
    args = ap.parse_args()

    pr_root = Path(args.pr_root).expanduser().resolve()
    out_root = Path(args.out_root).expanduser().resolve()

    runs: list[tuple[str, str]] = []
    if args.single_test:
        runs = [("stock_test", "fix_recoil_replay=0;recoil_snap_smooth_ms=0")]
    elif args.capture_pair:
        runs = [
            ("stock", "fix_recoil_replay=0;recoil_snap_smooth_ms=0"),
            ("qol_l1_l2", "fix_recoil_replay=1;recoil_snap_smooth_ms=35"),
        ]

    if not runs and not args.render:
        ap.print_help()
        return 0

    if runs:
        prepare_isolated_dir(DED_DIR, pr_root, server_port=16567, map_name=args.map, gamemode=args.gamemode, layer=args.layer)
        prepare_isolated_dir(CLI_DIR, pr_root)

        ns = argparse.Namespace(wine=None, wineserver=None, prefix=None, proton=None, compatdata=None)
        rt = prbench.resolve_runtime(ns)
        ensure_prefix_ready(rt, args.width, args.height)

    for label, qflags in runs:
        ok = run_single_capture(
            rt,
            label=label,
            qol_flags=qflags,
            out_dir=out_root / label,
            video_out=out_root / f"{label}_raw.mp4",
            width=args.width,
            height=args.height,
            fps=args.fps,
            rtt_ms=args.rtt_ms,
            jitter_ms=args.jitter_ms,
            shots=args.shots,
            off_ticks=args.off_ticks,
            fire_input_idx=args.fire_input_idx,
            team=args.team,
            spawn_group=args.spawn_group,
            hide_hud=args.hide_hud,
        )
        log_f = out_root / label / "recoil_showcase.log"
        if log_f.is_file():
            print(f"=== {label} recoil_showcase.log ===")
            print(log_f.read_text(errors="ignore").rstrip())
        if not ok:
            print(f"[{label}] FAILED", flush=True)
            return 1

    if args.render:
        rc = subprocess.call(
            [
                sys.executable,
                str(BENCH_DIR / "render_recoil_showcase.py"),
                "--data-dir", str(out_root),
                "--out", str(Path(args.video_out).expanduser().resolve()),
            ]
        )
        if rc != 0:
            return rc
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
