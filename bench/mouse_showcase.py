#!/usr/bin/env python3
"""Automated Raw Input & Humanoid Mouse Verification Harness for PR:BF2 (v1.9.0.1).

Spins up a local headless retail PR dedicated server (PRBF2_w32ded.exe) on UDP 16567,
places a deterministic UDP latency+jitter proxy on 127.0.0.1:16568 -> 16567,
and drives a retail PRBF2.exe client with real OS-level relative mouse packets
(SendInput MOUSEEVENTF_MOVE / LEFTDOWN / RIGHTDOWN) synthesizing deterministic
humanoid aiming across BOTH Hipfire and 4x ACOG ADS:
  1. Fine micro-adjustments + hard dead-stop holds
  2. Constant smooth tracking + dead-stop holds
  3. Jittered / hand-tremor movement + dead-stop holds
  4. Fast ballistic minimum-jerk swipes + sudden dead-stop holds
  5. Humanoid recoil compensation with mouse during bursts under MP ping+jitter

No video rendering; produces per-frame mouse_trace.csv and a quantitative PASS/FAIL report.
"""

from __future__ import annotations

import argparse
import csv
import heapq
import math
import os
import re
import shutil
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
sys.path.insert(0, str(BENCH_DIR))
import prbench  # noqa: E402
import recoil_showcase as rs  # noqa: E402

DED_DIR = BENCH_DIR / "runtime_mouse_ded"
CLI_DIR = BENCH_DIR / "runtime_mouse_cli"

PHASES_NON_FIRING = [
    "hip_micro",
    "hip_const",
    "hip_jitter",
    "hip_swipe",
    "ads_micro",
    "ads_const",
    "ads_jitter",
    "ads_swipe",
]
PHASES_FIRING = ["hip_recoil", "ads_recoil"]
ALL_PHASES = [
    "hip_micro", "hip_const", "hip_jitter", "hip_swipe", "hip_recoil",
    "ads_enter",
    "ads_micro", "ads_const", "ads_jitter", "ads_swipe", "ads_recoil",
]


class RealisticUdpProxy:
    """Loopback UDP proxy injecting deterministic RTT + smooth continuous jitter."""

    def __init__(
        self,
        listen_port: int,
        target_port: int,
        rtt_ms: float = 120.0,
        jitter_ms: float = 35.0,
    ) -> None:
        self.listen_port = listen_port
        self.target_port = target_port
        self.rtt_ms = rtt_ms
        self.jitter_ms = jitter_ms
        self._delay_active = False
        self._jitter_active = False
        self._t0 = 0.0
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self.c2s_count = 0
        self.s2c_count = 0

    def activate_delay(self) -> None:
        self._t0 = time.monotonic()
        self._delay_active = True

    def activate_jitter(self) -> None:
        self._t0 = time.monotonic()
        self._jitter_active = True

    def _one_way_delay_sec(self, is_s2c: bool) -> float:
        if not self._delay_active or self.rtt_ms <= 0.0:
            return 0.0
        base = (self.rtt_ms * 0.5) / 1000.0
        if not self._jitter_active or self.jitter_ms <= 0.0:
            return base
        t = time.monotonic() - self._t0
        phase = 0.7 if is_s2c else 0.0
        # Smooth multi-frequency bufferbloat wave (deterministic, bounded)
        wave = 0.5 + 0.35 * math.sin(2.0 * math.pi * 0.42 * t + phase) + 0.15 * math.sin(2.0 * math.pi * 1.15 * t)
        return max(0.010, base + wave * (self.jitter_ms * 0.5 / 1000.0))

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


def patch_infantry_mouse_sens(controls_path: Path, sens: float) -> None:
    """Set ControlMap.mouseSensitivity under InfantryPlayerInputControlMap in a disposable Controls.con."""
    if not controls_path.is_file():
        return
    text = controls_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    out: list[str] = []
    in_infantry = False
    wrote = False
    for ln in lines:
        stripped = ln.strip()
        if stripped.lower().startswith("controlmap.create "):
            if in_infantry and not wrote:
                out.append(f"ControlMap.mouseSensitivity {sens:.4f}")
                wrote = True
            in_infantry = (stripped.lower() == "controlmap.create infantryplayerinputcontrolmap")
            out.append(ln)
            continue
        if in_infantry and stripped.lower().startswith("controlmap.mousesensitivity "):
            out.append(f"ControlMap.mouseSensitivity {sens:.4f}")
            wrote = True
            continue
        out.append(ln)
    if in_infantry and not wrote:
        out.append(f"ControlMap.mouseSensitivity {sens:.4f}")
    controls_path.write_text("\r\n".join(out) + "\r\n", encoding="utf-8")


def seed_controls_sens(rt: prbench.WineRuntime, cli_dir: Path, sens: float) -> None:
    src_controls = cli_dir / "mods" / "pr" / "settings" / "Controls.con"
    patch_infantry_mouse_sens(src_controls, sens)
    # Also update isolated profile Controls.con if present (BF2 overrides settings/Controls.con from profile)
    for prof_dir in [
        rt.user_docs_dir / "Project Reality" / "Profiles" / "0001",
        rt.user_docs_dir / "Project Reality" / "Profiles" / "Default",
    ]:
        if prof_dir.is_dir():
            p_ctrl = prof_dir / "Controls.con"
            if p_ctrl.is_file():
                patch_infantry_mouse_sens(p_ctrl, sens)


def run_single(
    rt: prbench.WineRuntime,
    *,
    label: str,
    use_qol: bool,
    qol_flags: str,
    out_dir: Path,
    width: int,
    height: int,
    fps: int,
    poll_hz: int,
    rtt_ms: float,
    jitter_ms: float,
    seed: int,
    team: int,
    spawn_group: int,
    gamescope: bool,
) -> bool:
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    senv = rt.base_env()
    senv["WINEDLLOVERRIDES"] = "winedbg.exe=d"
    srv = subprocess.Popen(
        rt.build_cmd(DED_DIR / "PRBF2_w32ded.exe", ["+modPath", "mods/pr", "+noStatusMonitor", "1", "+dedicated", "1"]),
        cwd=str(DED_DIR), env=senv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    proxy = RealisticUdpProxy(16568, 16567, rtt_ms=rtt_ms, jitter_ms=jitter_ms)
    cli: subprocess.Popen[bytes] | None = None

    try:
        t0 = time.monotonic()
        if not rs.wait_for_udp_port(16567, timeout=25.0):
            print(f"[{label}] Timed out waiting for PRBF2_w32ded.exe on :16567", flush=True)
            return False
        print(f"[{label}] Server ready on :16567 in {time.monotonic() - t0:.2f}s", flush=True)
        time.sleep(1.5)
        proxy.start()

        cenv = rt.base_env()
        cenv["WINEDLLOVERRIDES"] = "d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b;winedbg.exe=d"
        cenv["PRBENCH_MOUSE_SHOWCASE"] = "1"
        cenv["PRBENCH_MOUSE_POLL_HZ"] = str(poll_hz)
        cenv["PRBENCH_MOUSE_SEED"] = hex(seed)
        cenv["PRBENCH_SHOWCASE_TEAM"] = str(team)
        cenv["PRBENCH_SHOWCASE_SPAWN_GROUP"] = str(spawn_group)
        cenv["PRBENCH_OUT_DIR"] = prbench.to_wine_path(out_dir)
        cenv["PRBENCH_LABEL"] = label
        cenv["PRBENCH_AUTO_JOIN"] = "1"
        cenv["PRBENCH_AUTO_RECORD"] = "0"
        cenv["PRBENCH_MIN_3D_DC"] = "120"
        cenv["PRBENCH_OVERLAY"] = "0"
        cenv["PRBENCH_HIDE_HUD"] = "0"
        cenv["PRBENCH_HIDE_CURSOR"] = "0"
        # Load pr_opti.dll on all runs (matching recoil/infantry/deviation showcases) to skip
        # dead GameSpy startup wait & speed up map loads; pr_opti has zero mouse/input hooks.
        cenv["PRBENCH_OPT_DLL"] = prbench.to_wine_path(CLI_DIR / "pr_opti.dll")
        cenv["PR_OPTI_FLAGS"] = "status_overlay=0;check_updates=0"
        if use_qol:
            cenv["PRBENCH_QOL_DLL"] = prbench.to_wine_path(CLI_DIR / "pr_qol.dll")
            cenv["PR_QOL_FLAGS"] = (
                f"fps_cap_game={fps};fps_cap_unfocused={fps};status_overlay=0;check_updates=0;{qol_flags}"
            )

        cmd = rt.build_cmd(
            CLI_DIR / "PRBF2.exe",
            [
                "+modPath", "mods/pr", "+multi", "1", "+restart", "1",
                "+fullscreen", "0", "+szx", str(width), "+szy", str(height),
                "+joinServer", "127.0.0.1", "+port", "16568",
                "+playerName", "PRMouseTest",
            ],
        )
        if gamescope and shutil.which("gamescope"):
            cmd = [
                "gamescope", "-w", str(width), "-h", str(height),
                "-W", str(width), "-H", str(height),
                "--force-grab-cursor", "--",
            ] + cmd

        # Clear stale pr_qol.log in CLI_DIR before run
        qol_log_src = CLI_DIR / "pr_qol.log"
        if qol_log_src.exists():
            qol_log_src.unlink()

        cli = subprocess.Popen(
            cmd, cwd=str(CLI_DIR), env=cenv,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

        spawn_flag = out_dir / "spawned.flag"
        preroll_flag = out_dir / "preroll.flag"
        t1 = time.monotonic()
        delay_started = False
        jitter_started = False
        last_log = -5.0
        while time.monotonic() - t1 < 160.0:
            if cli.poll() is not None:
                break
            dt = time.monotonic() - t1
            if not delay_started and spawn_flag.is_file():
                proxy.activate_delay()
                delay_started = True
            if not jitter_started and preroll_flag.is_file():
                proxy.activate_jitter()
                jitter_started = True
            if dt >= 35.0 and proxy.s2c_count < 5:
                print(f"[{label}] ABORT: handshake stalled (c2s={proxy.c2s_count} s2c={proxy.s2c_count})", flush=True)
                break
            if dt >= 75.0 and not delay_started:
                print(f"[{label}] ABORT: did not spawn within 75s", flush=True)
                break
            if dt - last_log >= 5.0:
                last_log = dt
                print(f"[{label}] t={dt:.1f}s c2s={proxy.c2s_count} s2c={proxy.s2c_count} delay={'ON' if delay_started else 'off'}", flush=True)
            time.sleep(0.02)

        rc = cli.poll()
        if qol_log_src.is_file():
            shutil.copy2(qol_log_src, out_dir / "pr_qol.log")
        print(f"[{label}] Client exited rc={rc} c2s={proxy.c2s_count} s2c={proxy.s2c_count}", flush=True)
        return rc == 0 and (out_dir / "mouse_trace.csv").is_file()
    finally:
        proxy.stop()
        for p in (cli, srv):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    p.kill()


def wrap180(deg: float) -> float:
    return (deg + 180.0) % 360.0 - 180.0


def parse_qol_log(log_path: Path) -> dict[str, Any]:
    out: dict[str, Any] = {"mismatches": 0}
    if not log_path.is_file():
        return out
    text = log_path.read_text(encoding="utf-8", errors="replace")
    for line in text.splitlines():
        if "mismatch" in line.lower():
            out["mismatches"] += 1
        if "input_stats:" in line or "net_stats:" in line:
            for k, v in re.findall(r"([a-zA-Z0-9_]+)=([0-9.\-]+)", line):
                out[k] = float(v) if "." in v else int(v)
    return out


def compute_expected_scale(
    player_fov: float,
    active_fov: float,
    retail_mod: float,
    zoom_sens_scale: bool,
    zoom_sens_coeff: float,
    ads_sens_scale: float,
) -> float:
    """Mirror computeLocalInfantryAimScale() in input_qol.cpp for exact ground-truth checking."""
    if not zoom_sens_scale and ads_sens_scale >= 0.9999:
        return 1.0
    if retail_mod <= 1e-5:
        return 1.0
    is_zoomed = (active_fov > player_fov + 0.01)
    base_mod = (1.0 / active_fov) if active_fov > 1.0 else 1.0
    fov_scale = 1.0
    if zoom_sens_scale and is_zoomed:
        t_cur = math.tan(0.5 * player_fov)
        t_base = math.tan(0.5 * active_fov)
        if t_cur > 1e-6 and t_base > 1e-6:
            if zoom_sens_coeff <= 0.001:
                ratio = t_cur / t_base
            else:
                ratio = math.atan(zoom_sens_coeff * t_cur) / math.atan(zoom_sens_coeff * t_base)
            fov_scale = max(0.04, min(1.0, ratio))
    ads_mul = ads_sens_scale if is_zoomed else 1.0
    desired = base_mod * fov_scale * ads_mul
    final_mod = min(desired, retail_mod)
    if final_mod >= retail_mod - 1e-5:
        return 1.0
    return max(0.04, min(1.0, final_mod / retail_mod))


def percentile(vals: list[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
    return s[idx]


def analyze_run(
    label: str,
    run_dir: Path,
    *,
    zoom_sens_scale: bool = False,
    zoom_sens_coeff: float = 0.0,
    ads_sens_scale: float = 1.0,
) -> dict[str, Any]:
    csv_path = run_dir / "mouse_trace.csv"
    rows = list(csv.DictReader(csv_path.open("r", encoding="utf-8", newline="")))
    if not rows:
        return {"label": label, "ok": False, "error": "empty trace"}

    qol = parse_qol_log(run_dir / "pr_qol.log")

    # Group rows by phase and compute ground-truth integrated expected angle per phase
    by_phase: dict[str, list[dict[str, Any]]] = {p: [] for p in ALL_PHASES}
    focused_n = 0
    for r in rows:
        p = r["phase"]
        if p in by_phase:
            by_phase[p].append(r)
        if int(r["is_focused"]) == 1:
            focused_n += 1

    focus_pct = 100.0 * focused_n / max(1, len(rows))
    hip_fovs = [float(r["player_fov"]) for r in by_phase["hip_micro"]]
    ads_fovs = [float(r["player_fov"]) for r in by_phase["ads_micro"]]
    hip_fov = sum(hip_fovs) / len(hip_fovs) if hip_fovs else 1.1
    ads_fov = sum(ads_fovs) / len(ads_fovs) if ads_fovs else 1.1
    ads_zoomed = (ads_fov < hip_fov - 0.15)

    phase_metrics: dict[str, dict[str, Any]] = {}
    prev_shots_end = 0
    for p in ALL_PHASES:
        pr = by_phase[p]
        if len(pr) < 3:
            continue

        # Integrate expected delta yaw/pitch from exact injected integer counts
        exp_dyaw = 0.0
        exp_dpitch = 0.0
        exp_yaw_series: list[float] = [0.0]
        exp_pitch_series: list[float] = [0.0]
        act_sim_yaw_series: list[float] = [0.0]
        act_sim_pitch_series: list[float] = [0.0]
        act_ren_yaw_series: list[float] = [0.0]
        act_ren_pitch_series: list[float] = [0.0]
        ren_vs_exp: list[float] = []

        y0 = float(pr[0]["sim_yaw"])
        p0 = float(pr[0]["sim_pitch"])
        ry0 = float(pr[0]["render_yaw"])
        rp0 = float(pr[0]["render_pitch"])
        prev_dx = int(pr[0]["inj_dx"])
        prev_dy = int(pr[0]["inj_dy"])

        rec_events_sum = 0
        rec_max_snap = 0.0
        shots_end = int(pr[-1]["shot_count"])
        shots_in_phase = max(0, shots_end - prev_shots_end)
        prev_shots_end = shots_end

        # Track hold windows (is_hold == 1 grouped by hold_id)
        holds: dict[int, list[dict[str, Any]]] = {}

        for idx, r in enumerate(pr):
            cur_dx = int(r["inj_dx"])
            cur_dy = int(r["inj_dy"])
            ddx = cur_dx - prev_dx
            ddy = cur_dy - prev_dy
            prev_dx = cur_dx
            prev_dy = cur_dy

            dpc_x = float(r["deg_per_count_x"])
            dpc_y = float(r["deg_per_count_y"])
            scale = compute_expected_scale(
                float(r["player_fov"]),
                float(r["active_fov"]),
                float(r["retail_mod"]),
                zoom_sens_scale,
                zoom_sens_coeff,
                ads_sens_scale,
            )
            exp_dyaw += ddx * dpc_x * scale
            exp_dpitch += ddy * dpc_y * scale

            sim_y = float(r["sim_yaw"])
            sim_p = float(r["sim_pitch"])
            ren_y = float(r["render_yaw"])
            ren_p = float(r["render_pitch"])

            if idx > 0:
                exp_yaw_series.append(exp_dyaw)
                exp_pitch_series.append(exp_dpitch)
                act_sim_yaw_series.append(wrap180(sim_y - y0))
                act_sim_pitch_series.append(sim_p - p0)
                act_ren_yaw_series.append(wrap180(ren_y - ry0))
                act_ren_pitch_series.append(ren_p - rp0)

            rve = math.hypot(wrap180((ren_y - ry0) - exp_dyaw), (ren_p - rp0) - exp_dpitch)
            ren_vs_exp.append(rve)

            rec_events_sum += int(r["rec_events"])
            rec_max_snap = max(rec_max_snap, float(r["rec_snap_deg"]))

            if int(r["is_hold"]) == 1:
                hid = int(r["hold_id"])
                holds.setdefault(hid, []).append(r)

        # Measure post-stop drift across every dead-stop hold window:
        # Allow 75ms settle for final 1-2 sim ticks after motion stops, then measure max render & sim drift!
        max_hold_render_drift = 0.0
        max_hold_sim_drift = 0.0
        for hid, hrows in holds.items():
            if len(hrows) < 4:
                continue
            t_start = float(hrows[0]["time_ms"])
            settled = [hr for hr in hrows if float(hr["time_ms"]) - t_start >= 75.0]
            if len(settled) < 2:
                continue
            ry_ref = float(settled[0]["render_yaw"])
            rp_ref = float(settled[0]["render_pitch"])
            sy_ref = float(settled[0]["sim_yaw"])
            sp_ref = float(settled[0]["sim_pitch"])
            for hr in settled[1:]:
                rd = math.hypot(wrap180(float(hr["render_yaw"]) - ry_ref), float(hr["render_pitch"]) - rp_ref)
                sd = math.hypot(wrap180(float(hr["sim_yaw"]) - sy_ref), float(hr["sim_pitch"]) - sp_ref)
                max_hold_render_drift = max(max_hold_render_drift, rd)
                max_hold_sim_drift = max(max_hold_sim_drift, sd)

        # Peak rendered excursion ratio (avoids 30Hz sim aliasing on 11-18Hz hand-tremor jitter!)
        exp_excursion = max((math.hypot(x, y) for x, y in zip(exp_yaw_series, exp_pitch_series)), default=0.0)
        act_excursion = max((math.hypot(x, y) for x, y in zip(act_ren_yaw_series, act_ren_pitch_series)), default=0.0)
        excursion_ratio_pct = (100.0 * act_excursion / exp_excursion) if exp_excursion > 0.02 else 100.0

        # End-of-phase residual tracking error (actual sim vs expected at final settled frame)
        end_track_err = math.hypot(
            act_sim_yaw_series[-1] - exp_yaw_series[-1],
            act_sim_pitch_series[-1] - exp_pitch_series[-1],
        )

        # Firing-phase specific aim-stability metrics (how well recoil compensation held aim)
        max_aim_dev = max((math.hypot(x, y) for x, y in zip(act_ren_yaw_series, act_ren_pitch_series)), default=0.0)
        final_aim_err = math.hypot(act_sim_yaw_series[-1], act_sim_pitch_series[-1])

        phase_metrics[p] = {
            "frames": len(pr),
            "exp_exc_deg": exp_excursion,
            "act_exc_deg": act_excursion,
            "fidelity_pct": excursion_ratio_pct,
            "end_err_deg": end_track_err,
            "rve_p95_deg": percentile(ren_vs_exp, 95.0),
            "rve_max_deg": max(ren_vs_exp) if ren_vs_exp else 0.0,
            "hold_ren_drift_deg": max_hold_render_drift,
            "hold_sim_drift_deg": max_hold_sim_drift,
            "rec_events": rec_events_sum,
            "rec_max_deg": rec_max_snap,
            "shots": shots_in_phase,
            "max_aim_dev_deg": max_aim_dev,
            "final_aim_err_deg": final_aim_err,
        }

    return {
        "label": label,
        "ok": True,
        "frames": len(rows),
        "focus_pct": focus_pct,
        "hip_fov": hip_fov,
        "ads_fov": ads_fov,
        "ads_zoomed": ads_zoomed,
        "phases": phase_metrics,
        "qol": qol,
    }


def print_report(results: list[dict[str, Any]], *, jitter_ms: float = 0.0) -> bool:
    print("\n" + "=" * 112)
    print("RAW INPUT & HUMANOID MOUSE VERIFICATION REPORT (Hipfire + 4x ACOG ADS + Recoil Compensation)")
    print("=" * 112)
    all_pass = True

    for res in results:
        label = res["label"]
        if not res.get("ok"):
            print(f"\n[{label}] FAILED: {res.get('error')}")
            all_pass = False
            continue
        qol = res["qol"]
        print(
            f"\n>>> RUN: {label} | frames={res['frames']} | focus={res['focus_pct']:.1f}% | "
            f"FOV hip={res['hip_fov']:.3f} -> ads={res['ads_fov']:.3f} ({'ADS OK' if res['ads_zoomed'] else 'ADS FAILED!'})"
        )
        if "raw_packets" in qol:
            print(
                f"    pr_qol: mismatches={qol.get('mismatches', 0)} raw_reg={qol.get('raw_registered', 0)} "
                f"raw_pkts={qol.get('raw_packets', 0)} axis_quant_adj={qol.get('axis_quant_adjusted', 0)} "
                f"zoom_scaled={qol.get('zoom_scaled_calls', 0)} clips={qol.get('cursor_clips', 0)} "
                f"recoil_shots={qol.get('recoil_shots', 0)} recoil_smooth={qol.get('recoil_snaps_smoothed', 0)}"
            )
        print(
            f"    {'Phase':<12} {'ExpExc':>7} {'ActExc':>7} {'Fidel%':>7} {'EndErr':>7} "
            f"{'Trk_p95':>8} {'Trk_max':>8} {'StopDrf':>8} {'RecEv':>6} {'RecMax':>7} {'Shots':>6}"
        )
        print("    " + "-" * 96)

        pm = res["phases"]
        for p in PHASES_NON_FIRING + PHASES_FIRING:
            if p not in pm:
                continue
            m = pm[p]
            if p in PHASES_FIRING:
                print(
                    f"    {p:<12} {'(fire)':>7} {m['max_aim_dev_deg']:>6.2f}° {'--':>7} {m['final_aim_err_deg']:>6.2f}° "
                    f"{'--':>8} {'--':>8} {m['hold_ren_drift_deg']:>7.4f}° "
                    f"{m['rec_events']:>6d} {m['rec_max_deg']:>6.2f}° {m['shots']:>6d}"
                )
            else:
                print(
                    f"    {p:<12} {m['exp_exc_deg']:>6.2f}° {m['act_exc_deg']:>6.2f}° {m['fidelity_pct']:>6.1f}% "
                    f"{m['end_err_deg']:>6.3f}° {m['rve_p95_deg']:>7.3f}° {m['rve_max_deg']:>7.3f}° "
                    f"{m['hold_ren_drift_deg']:>7.4f}° {m['rec_events']:>6d} {m['rec_max_deg']:>6.2f}° {m['shots']:>6d}"
                )

        # Evaluate assertions for pr_qol runs
        if label != "stock":
            issues: list[str] = []
            if qol.get("mismatches", 0) != 0:
                issues.append(f"hook mismatches={qol.get('mismatches')}")
            if not res["ads_zoomed"]:
                issues.append("RMB ADS toggle did not zoom FOV")
            if qol.get("raw_registered", 0) != 1 or qol.get("raw_packets", 0) < 500:
                issues.append(f"raw_input inactive (reg={qol.get('raw_registered')} pkts={qol.get('raw_packets')})")
            for p in PHASES_NON_FIRING:
                m = pm.get(p)
                if not m:
                    issues.append(f"missing phase {p}")
                    continue
                # Account for a single 1-tick UDP jitter server-clock repeat (<= 0.5°) when jitter_ms > 0
                jitter_slack = m["rec_max_deg"] if (jitter_ms > 0.0 and m["rec_events"] <= 1 and m["rec_max_deg"] <= 0.5) else 0.0
                tol_deg = max(0.035 * m["exp_exc_deg"], 0.025) + jitter_slack
                if abs(m["act_exc_deg"] - m["exp_exc_deg"]) > tol_deg:
                    issues.append(
                        f"{p}: excursion {m['act_exc_deg']:.3f}° vs exp {m['exp_exc_deg']:.3f}° ({m['fidelity_pct']:.1f}%)"
                    )
                if m["hold_ren_drift_deg"] > 0.03:
                    issues.append(f"{p}: post-stop drift {m['hold_ren_drift_deg']:.4f}° > 0.03°")
                max_allowed_rec = 1 if jitter_ms > 0.0 else 0
                if m["rec_events"] > max_allowed_rec or (m["rec_events"] > 0 and m["rec_max_deg"] > 0.5):
                    issues.append(f"{p}: non-firing MP server reconciles={m['rec_events']} (max={m['rec_max_deg']:.2f}°)")
            for p in PHASES_FIRING:
                m = pm.get(p)
                if not m or m["shots"] < 5:
                    issues.append(f"{p}: expected 5 shots, got {m['shots'] if m else 0}")
                elif m["hold_ren_drift_deg"] > 0.05:
                    issues.append(f"{p}: post-burst stop drift {m['hold_ren_drift_deg']:.4f}° > 0.05°")
            if label == "qol_zoom" and qol.get("zoom_scaled_calls", 0) == 0:
                issues.append("qol_zoom: zoom_scaled_calls == 0 (pre-wire scaling never engaged)")
            if issues:
                all_pass = False
                print(f"    STATUS: FAIL -> {'; '.join(issues)}")
            else:
                print("    STATUS: PASS (all hipfire, ADS, dead-stop, MP parity & recoil-comp checks passed)")

    print("\n" + "=" * 112)
    return all_pass


def main() -> int:
    ap = argparse.ArgumentParser(description="PR:BF2 Raw Input & Humanoid Mouse Verification Harness")
    ap.add_argument("--pr-root", default=os.environ.get("PRBENCH_PR_ROOT", "/run/media/eon/ssd1/games/prbf2"))
    ap.add_argument("--map", default="test_bootcamp")
    ap.add_argument("--gamemode", default="gpm_cq")
    ap.add_argument("--layer", type=int, default=64)
    ap.add_argument("--team", type=int, default=2)
    ap.add_argument("--spawn-group", type=int, default=1)
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--fps", type=int, default=120)
    ap.add_argument("--poll-hz", type=int, default=1000, help="Mouse SendInput rate in Hz (e.g. 1000 or 4000)")
    ap.add_argument("--mouse-sens", type=float, default=0.25, help="Infantry ControlMap.mouseSensitivity")
    ap.add_argument("--rtt-ms", type=float, default=120.0, help="Simulated MP round-trip latency (ms)")
    ap.add_argument("--jitter-ms", type=float, default=35.0, help="Simulated MP jitter amplitude (ms)")
    ap.add_argument("--seed", type=lambda x: int(x, 0), default=0x50524D53514F4C31)
    ap.add_argument("--runs", default="stock,qol_raw,qol_zoom", help="Comma-separated runs: stock,qol_raw,qol_zoom")
    ap.add_argument("--gamescope", action="store_true", help="Run inside isolated gamescope for guaranteed focus")
    ap.add_argument("--analyze-only", action="store_true", help="Re-analyze existing CSVs in --out-root")
    ap.add_argument("--out-root", default=str(BENCH_DIR / "results" / "mouse_showcase"))
    args = ap.parse_args()

    pr_root = Path(args.pr_root).expanduser().resolve()
    out_root = Path(args.out_root).expanduser().resolve()
    run_names = [x.strip() for x in args.runs.split(",") if x.strip()]

    run_specs: dict[str, dict[str, Any]] = {
        "stock": {
            "use_qol": False,
            "qol_flags": "",
            "zoom_sens_scale": False,
            "zoom_sens_coeff": 0.0,
            "ads_sens_scale": 1.0,
        },
        "qol_raw": {
            "use_qol": True,
            "qol_flags": (
                "raw_input=1;fix_look_deadzone=1;fix_axis_quantization=1;fix_dropped_taps=1;"
                "fix_recoil_replay=1;recoil_snap_smooth_ms=35;zoom_sens_scale=0;ads_sens_scale=1.00"
            ),
            "zoom_sens_scale": False,
            "zoom_sens_coeff": 0.0,
            "ads_sens_scale": 1.0,
        },
        "qol_zoom": {
            "use_qol": True,
            "qol_flags": (
                "raw_input=1;fix_look_deadzone=1;fix_axis_quantization=1;fix_dropped_taps=1;"
                "fix_recoil_replay=1;recoil_snap_smooth_ms=35;zoom_sens_scale=1;zoom_sens_coeff=0.00;ads_sens_scale=0.85"
            ),
            "zoom_sens_scale": True,
            "zoom_sens_coeff": 0.0,
            "ads_sens_scale": 0.85,
        },
    }

    if not args.analyze_only:
        rs.prepare_isolated_dir(
            DED_DIR, pr_root, server_port=16567,
            map_name=args.map, gamemode=args.gamemode, layer=args.layer,
        )
        rs.prepare_isolated_dir(CLI_DIR, pr_root)
        ns = argparse.Namespace(wine=None, wineserver=None, prefix=None, proton=None, compatdata=None)
        rt = prbench.resolve_runtime(ns)
        rs.ensure_prefix_ready(rt, args.width, args.height)
        seed_controls_sens(rt, CLI_DIR, args.mouse_sens)

        for name in run_names:
            if name not in run_specs:
                print(f"Unknown run '{name}' (valid: {', '.join(run_specs)})", file=sys.stderr)
                return 2
            spec = run_specs[name]
            ok = run_single(
                rt,
                label=name,
                use_qol=spec["use_qol"],
                qol_flags=spec["qol_flags"],
                out_dir=out_root / name,
                width=args.width,
                height=args.height,
                fps=args.fps,
                poll_hz=args.poll_hz,
                rtt_ms=args.rtt_ms,
                jitter_ms=args.jitter_ms,
                seed=args.seed,
                team=args.team,
                spawn_group=args.spawn_group,
                gamescope=args.gamescope,
            )
            log_f = out_root / name / "mouse_showcase.log"
            if log_f.is_file():
                print(f"--- {name} mouse_showcase.log ---")
                print(log_f.read_text(errors="ignore").rstrip())
            if not ok:
                print(f"[{name}] CAPTURE FAILED", flush=True)
                return 1

    results: list[dict[str, Any]] = []
    for name in run_names:
        spec = run_specs[name]
        results.append(
            analyze_run(
                name,
                out_root / name,
                zoom_sens_scale=spec["zoom_sens_scale"],
                zoom_sens_coeff=spec["zoom_sens_coeff"],
                ads_sens_scale=spec["ads_sens_scale"],
            )
        )

    passed = print_report(results, jitter_ms=args.jitter_ms)
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
