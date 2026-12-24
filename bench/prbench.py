#!/usr/bin/env python3
"""
PR:BF2 Proton Benchmark Harness & A/B Comparison Tool (prbench).

Runs unmodified 32-bit retail PRBF2.exe + RendDX9.dll + rhooks.dll directly via
Steam Proton (bypassing PRLauncher and menus), with our 32-bit d3d9.dll ImGui
performance metrics proxy hook and non-destructive overlay staging.

Usage examples:
  python3 bench/prbench.py build
  python3 bench/prbench.py run --map fallujah_west
  python3 bench/prbench.py run --map fallujah_west --label baseline --no-overlay --max-frames 300
  python3 bench/prbench.py run --map fallujah_west --staging staging --label opti_m1 --baseline bench/results/baseline/prbench_summary.json
  python3 bench/prbench.py timedemo --demo bench/demos/fallujah.bf2demo --cam bench/demos/fallujah.bf2cam --label td_base
  python3 bench/prbench.py compare bench/results/baseline/prbench_summary.json bench/results/opti_m1/prbench_summary.json
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
BENCH_DIR = REPO_ROOT / "bench"
HOOK_DIR = BENCH_DIR / "hook"
BUILD_DLL = BENCH_DIR / "build" / "d3d9.dll"
RUNTIME_DIR = BENCH_DIR / "runtime"
RESULTS_DIR = BENCH_DIR / "results"

DEFAULT_PR_ROOT = Path(os.environ.get("PRBENCH_PR_ROOT") or os.environ.get("PRBF2_ROOT") or "prbf2")
DEFAULT_STEAM_ROOT = Path.home() / ".local" / "share" / "Steam"
DEFAULT_COMPATDATA = Path.home() / ".local" / "share" / "pr-bench" / "compatdata"


def to_wine_path(p: Path) -> str:
    return "Z:" + str(p.resolve()).replace("/", "\\")


def find_proton(override: str | None = None) -> Path:
    if override:
        p = Path(override).expanduser()
        if p.is_dir():
            p = p / "proton"
        if p.is_file():
            return p
        raise FileNotFoundError(f"Proton executable not found at {override}")

    env_proton = os.environ.get("PRBENCH_PROTON")
    if env_proton:
        return find_proton(env_proton)

    candidates: list[Path] = []
    compat_d = DEFAULT_STEAM_ROOT / "compatibilitytools.d"
    if compat_d.is_dir():
        candidates.extend(sorted(compat_d.glob("GE-Proton*/proton"), reverse=True))
        candidates.extend(sorted(compat_d.glob("Proton*/proton"), reverse=True))
    steam_common = DEFAULT_STEAM_ROOT / "steamapps" / "common"
    if steam_common.is_dir():
        candidates.extend(sorted(steam_common.glob("Proton*/proton"), reverse=True))

    for c in candidates:
        if c.is_file():
            return c
    raise FileNotFoundError(
        "No Steam Proton installation found. Pass --proton /path/to/GE-Proton/proton "
        "or set PRBENCH_PROTON."
    )


def ensure_dll_built(force: bool = False) -> Path:
    if BUILD_DLL.is_file() and not force:
        return BUILD_DLL
    build_sh = HOOK_DIR / "build.sh"
    print(f"[prbench] Building 32-bit d3d9.dll via {build_sh} ...")
    subprocess.run([str(build_sh)], check=True)
    if not BUILD_DLL.is_file():
        raise RuntimeError(f"Build succeeded but {BUILD_DLL} was not produced")
    return BUILD_DLL


def _link_or_copy(src: Path, dst: Path, copy: bool = False) -> None:
    if dst.exists() or dst.is_symlink():
        if dst.is_symlink() or dst.is_file():
            dst.unlink()
        elif dst.is_dir():
            shutil.rmtree(dst)
    if copy:
        shutil.copy2(src, dst)
    else:
        os.symlink(src, dst)


def build_overlay_mod(pr_mod_dir: Path, staging_dir: Path, overlay_mod_dir: Path) -> None:
    """Create a zero-copy symlink overlay mod combining retail mods/pr with staged files."""
    if overlay_mod_dir.exists() or overlay_mod_dir.is_symlink():
        if overlay_mod_dir.is_symlink():
            overlay_mod_dir.unlink()
        else:
            shutil.rmtree(overlay_mod_dir)
    overlay_mod_dir.mkdir(parents=True, exist_ok=True)

    # Normalize staging root: accept either <staging>/mods/pr/... or <staging>/content/...
    if (staging_dir / "mods" / "pr").is_dir():
        stage_root = staging_dir / "mods" / "pr"
    else:
        stage_root = staging_dir

    # Collect relative paths of all staged files (case-insensitive map)
    staged_files: dict[str, Path] = {}
    staged_dirs: set[str] = set()
    for p in stage_root.rglob("*"):
        if p.is_file():
            rel = p.relative_to(stage_root).as_posix()
            staged_files[rel.lower()] = p
            parent = p.relative_to(stage_root).parent
            while str(parent) not in ("", "."):
                staged_dirs.add(parent.as_posix().lower())
                parent = parent.parent

    def mirror_dir(src_dir: Path, dst_dir: Path, rel_prefix: str = "") -> None:
        dst_dir.mkdir(parents=True, exist_ok=True)
        seen_lower: set[str] = set()
        for entry in src_dir.iterdir():
            rel = f"{rel_prefix}/{entry.name}".lstrip("/")
            rel_l = rel.lower()
            seen_lower.add(rel_l)
            target = dst_dir / entry.name
            if entry.is_file():
                if rel_l in staged_files:
                    os.symlink(staged_files[rel_l].resolve(), target)
                else:
                    os.symlink(entry, target)
            elif entry.is_dir():
                if rel_l in staged_dirs:
                    mirror_dir(entry, target, rel)
                else:
                    os.symlink(entry, target)

        # Also add any brand-new staged files inside this directory
        for rel_l, sp in staged_files.items():
            sp_rel = sp.relative_to(stage_root)
            sp_parent_l = sp_rel.parent.as_posix().lower()
            if sp_parent_l == ".":
                sp_parent_l = ""
            if sp_parent_l == rel_prefix.lower() and rel_l not in seen_lower:
                os.symlink(sp.resolve(), dst_dir / sp.name)

    mirror_dir(pr_mod_dir, overlay_mod_dir)
    print(f"[prbench] Staged overlay mod ready ({len(staged_files)} overridden files) -> {overlay_mod_dir}")


def _build_layer_factions_zip(src_zip: Path, dst_zip: Path, gamemode: str, layer: int) -> Path:
    """Create a patched factions_server.zip pinning setLayerMode.tweak for demo playback."""
    import zipfile

    dst_zip.parent.mkdir(parents=True, exist_ok=True)
    tweak_body = (
        "var v_mode\r\n"
        "var v_layer\r\n"
        f'v_mode = "{gamemode}"\r\n'
        f'v_layer = "{layer}"\r\n'
    )
    with zipfile.ZipFile(src_zip, "r") as zin, zipfile.ZipFile(dst_zip, "w", compression=zipfile.ZIP_DEFLATED) as zout:
        for item in zin.infolist():
            if "setlayermode.tweak" in item.filename.lower():
                zout.writestr(item, tweak_body)
            else:
                zout.writestr(item, zin.read(item.filename))
    return dst_zip


def prepare_runtime(
    pr_root: Path,
    use_hook: bool,
    staging_dir: Path | None,
    demo_layer: tuple[str, int] | None = None,
    opt_dll: Path | None = None,
    qol_dll: Path | None = None,
    memory_dll: Path | None = None,
) -> tuple[Path, str]:
    """
    Build non-destructive bench/runtime/ mirroring pr_root without touching pr_root.
    PRBF2.exe and RendDX9.dll are copied as real files so Wine always resolves
    app-dir DLL search order to bench/runtime/d3d9.dll.
    """
    if not (pr_root / "PRBF2.exe").is_file():
        raise FileNotFoundError(f"PRBF2.exe not found under {pr_root}")

    RUNTIME_DIR.mkdir(parents=True, exist_ok=True)

    # Copy small core binaries so Wine's app-dir lookup never dereferences past runtime/
    copy_names = {"PRBF2.exe", "PRBF2_w32ded.exe", "RendDX9.dll", "rhooks.dll"}
    skip_names = {"mods", "demos", "d3d9.dll", "temp"}

    for entry in pr_root.iterdir():
        if entry.name in skip_names:
            continue
        dst = RUNTIME_DIR / entry.name
        if entry.name in copy_names:
            if not dst.is_file() or dst.is_symlink() or dst.stat().st_size != entry.stat().st_size:
                _link_or_copy(entry, dst, copy=True)
        else:
            if not dst.is_symlink() or os.readlink(dst) != str(entry):
                _link_or_copy(entry, dst, copy=False)

    # Writable temp & demos dirs
    (RUNTIME_DIR / "temp").mkdir(exist_ok=True)
    demos_dst = RUNTIME_DIR / "demos"
    demos_dst.mkdir(exist_ok=True)
    demos_src = pr_root / "demos"
    if demos_src.is_dir():
        for d in demos_src.iterdir():
            t = demos_dst / d.name
            if not t.exists() and not t.is_symlink():
                os.symlink(d, t)

    # Hook DLL
    dll_dst = RUNTIME_DIR / "d3d9.dll"
    if use_hook:
        built = ensure_dll_built(force=False)
        _link_or_copy(built, dll_dst, copy=True)
    elif dll_dst.exists() or dll_dst.is_symlink():
        dll_dst.unlink()

    # Optional drop-in runtime Memory.dll override (restores retail symlink when omitted)
    mem_dst = RUNTIME_DIR / "Memory.dll"
    if memory_dll is not None:
        if not memory_dll.is_file():
            raise FileNotFoundError(f"Custom Memory.dll not found: {memory_dll}")
        _link_or_copy(memory_dll.resolve(), mem_dst, copy=True)
    else:
        retail_mem = pr_root / "Memory.dll"
        if retail_mem.exists() and (not mem_dst.is_symlink() or os.readlink(mem_dst) != str(retail_mem)):
            _link_or_copy(retail_mem, mem_dst, copy=False)

    # Optional companion runtime optimization DLL (loaded by d3d9.dll via PRBENCH_OPT_DLL)
    opt_dst = RUNTIME_DIR / "pr_opti.dll"
    if opt_dll is not None:
        if not opt_dll.is_file():
            raise FileNotFoundError(f"Runtime optimization DLL not found: {opt_dll}")
        _link_or_copy(opt_dll.resolve(), opt_dst, copy=True)
    elif opt_dst.exists() or opt_dst.is_symlink():
        opt_dst.unlink()

    # Optional companion client QoL DLL (loaded by d3d9.dll via PRBENCH_QOL_DLL)
    qol_dst = RUNTIME_DIR / "pr_qol.dll"
    if qol_dll is not None:
        if not qol_dll.is_file():
            raise FileNotFoundError(f"Runtime QoL DLL not found: {qol_dll}")
        _link_or_copy(qol_dll.resolve(), qol_dst, copy=True)
    elif qol_dst.exists() or qol_dst.is_symlink():
        qol_dst.unlink()

    # Mods dir (always keep retail mods/pr read-only via symlink)
    mods_dst = RUNTIME_DIR / "mods"
    mods_dst.mkdir(exist_ok=True)
    pr_link = mods_dst / "pr"
    pr_src = pr_root / "mods" / "pr"
    if not pr_link.is_symlink() or os.readlink(pr_link) != str(pr_src):
        _link_or_copy(pr_src, pr_link, copy=False)

    mod_path = "mods/pr"
    if staging_dir is not None or demo_layer is not None:
        overlay_name = "pr_opti" if staging_dir is not None else "pr_demo"
        overlay_dir = mods_dst / overlay_name
        if staging_dir is not None:
            build_overlay_mod(pr_src, staging_dir.resolve(), overlay_dir)
        else:
            # Lightweight overlay mirroring retail mods/pr without mutating retail
            if overlay_dir.exists() or overlay_dir.is_symlink():
                shutil.rmtree(overlay_dir) if overlay_dir.is_dir() and not overlay_dir.is_symlink() else overlay_dir.unlink()
            overlay_dir.mkdir(parents=True, exist_ok=True)
            for entry in pr_src.iterdir():
                if entry.name.lower() == "content":
                    c_dst = overlay_dir / entry.name
                    c_dst.mkdir(exist_ok=True)
                    for ce in entry.iterdir():
                        os.symlink(ce, c_dst / ce.name)
                else:
                    os.symlink(entry, overlay_dir / entry.name)

        if demo_layer is not None:
            gm, layer = demo_layer
            content_dir = overlay_dir / "content"
            if content_dir.is_symlink():
                real_content = content_dir.resolve()
                content_dir.unlink()
                content_dir.mkdir(exist_ok=True)
                for ce in real_content.iterdir():
                    os.symlink(ce, content_dir / ce.name)
            fac_dst = content_dir / "factions_server.zip"
            fac_src = fac_dst.resolve() if fac_dst.exists() else (pr_src / "content" / "factions_server.zip")
            patched_zip = RUNTIME_DIR / "temp" / f"factions_server_{gm}_{layer}.zip"
            _build_layer_factions_zip(fac_src, patched_zip, gm, layer)
            _link_or_copy(patched_zip, fac_dst, copy=False)
            print(f"[prbench] Demo layer overlay active: v_mode={gm!r}, v_layer={layer!r}")

        mod_path = f"mods/{overlay_name}"

    return RUNTIME_DIR / "PRBF2.exe", mod_path


DX9_REDIST_DEFAULT = Path.home() / ".cache" / "winetricks" / "directx9" / "directx_Jun2010_redist.exe"
DX9_NATIVE_DLLS = (
    ("d3dx9_24.dll", "Feb2005_d3dx9_24_x86.cab"),
    ("d3dx9_43.dll", "Jun2010_d3dx9_43_x86.cab"),
    ("d3dcompiler_43.dll", "Jun2010_D3DCompiler_43_x86.cab"),
)


def ensure_native_dx9_dlls(compatdata: Path) -> None:
    """Auto-extract native 32-bit d3dx9/d3dcompiler DLLs into syswow64 if missing or Wine stubs."""
    syswow64 = compatdata / "pfx" / "drive_c" / "windows" / "syswow64"
    if not syswow64.is_dir():
        return
    # Native Jun2010/Feb2005 DLLs are ~1.9-2.2 MB; Wine builtin stubs are smaller (~0.3-1.1 MB).
    missing = [
        (dll, cab) for dll, cab in DX9_NATIVE_DLLS
        if not (syswow64 / dll).is_file() or (syswow64 / dll).stat().st_size < 1_500_000
    ]
    if not missing:
        return
    if not DX9_REDIST_DEFAULT.is_file():
        print(f"[prbench] WARN: Missing native DX9 DLLs {[d for d, _ in missing]} and {DX9_REDIST_DEFAULT} not found.")
        return
    cabextract = shutil.which("cabextract")
    if not cabextract:
        print(f"[prbench] WARN: cabextract not found; cannot auto-extract {[d for d, _ in missing]}.")
        return
    import tempfile
    with tempfile.TemporaryDirectory(prefix="prbench_dx9_") as td:
        td_path = Path(td)
        for dll, cab in missing:
            print(f"[prbench] Extracting native {dll} from {cab} ...")
            subprocess.run(
                [cabextract, "-q", "-d", str(td_path), "-F", cab, str(DX9_REDIST_DEFAULT)],
                check=True,
            )
            cab_file = td_path / cab
            if not cab_file.is_file():
                continue
            subprocess.run(
                [cabextract, "-q", "-d", str(td_path), "-F", dll, str(cab_file)],
                check=True,
            )
            extracted = td_path / dll
            if not extracted.is_file():
                # Case-insensitive fallback
                for cand in td_path.iterdir():
                    if cand.name.lower() == dll.lower():
                        extracted = cand
                        break
            if extracted.is_file():
                shutil.copy2(extracted, syswow64 / dll)
                print(f"[prbench] Installed native {dll} ({(syswow64 / dll).stat().st_size:,} bytes) -> {syswow64 / dll}")


def detect_default_layer(pr_root: Path, map_name: str) -> tuple[str, int]:
    """Pick a layer that uses the map's default init.con factions (no mode-specific faction override)."""
    import re
    import zipfile

    server_zip = pr_root / "mods" / "pr" / "levels" / map_name / "server.zip"
    if not server_zip.is_file():
        return ("gpm_cq", 64)
    with zipfile.ZipFile(server_zip) as z:
        names = z.namelist()
        modes = sorted({
            (mm.group(1).lower(), int(mm.group(2)))
            for n in names
            for mm in [re.match(r"gamemodes/(gpm_[^/]+)/(\d+)/", n, re.I)]
            if mm
        })
        if not modes:
            return ("gpm_cq", 64)
        init_name = next((n for n in names if n.lower() == "init.con"), None)
        init_txt = z.read(init_name).decode("latin1", errors="ignore") if init_name else ""
        overrides: set[tuple[str, int]] = set()
        cur_mode: str | None = None
        cur_layer: int | None = None
        for raw in init_txt.splitlines():
            line = raw.strip().lower()
            mm = re.match(r'if\s+v_mode\s*==\s*"?([^"]+)"?', line)
            if mm:
                cur_mode = mm.group(1).strip()
                cur_layer = None
                continue
            ml = re.match(r'if\s+v_layer\s*==\s*"?(\d+)"?', line)
            if ml and cur_mode:
                cur_layer = int(ml.group(1))
                continue
            if cur_mode and cur_layer is not None:
                if "faction_init.con" in line or re.match(r"include\s+init_", line):
                    overrides.add((cur_mode, cur_layer))
            if line == "endif":
                if cur_layer is not None:
                    cur_layer = None
                else:
                    cur_mode = None

        safe = [m for m in modes if m not in overrides]
        pool = safe if safe else modes
        mode_rank = {
            "gpm_cq": 0,
            "gpm_insurgency": 1,
            "gpm_skirmish": 2,
            "gpm_vehicles": 3,
            "gpm_coop": 4,
        }
        # Prefer standard modes (non-coop) and 64 -> 32 -> 128 -> 16 layer size
        size_rank = {64: 0, 32: 1, 128: 2, 16: 3}
        best = min(pool, key=lambda pair: (mode_rank.get(pair[0], 9), size_rank.get(pair[1], 9)))
        return best


def seed_video_profile(compatdata: Path, width: int, height: int, quality: str = "high") -> None:
    """Seed deterministic PR:BF2 profile + graphics settings (VSync OFF, fixed quality) in the Proton prefix."""
    docs_root = compatdata / "pfx" / "drive_c" / "users" / "steamuser" / "Documents"
    docs_root.mkdir(parents=True, exist_ok=True)

    q = 3 if quality == "high" else (2 if quality == "medium" else 1)
    video_con = (
        f"VideoSettings.setTerrainQuality {q}\r\n"
        f"VideoSettings.setGeometryQuality {q}\r\n"
        f"VideoSettings.setLightingQuality {q}\r\n"
        f"VideoSettings.setDynamicLightingQuality {q}\r\n"
        f"VideoSettings.setDynamicShadowsQuality {q}\r\n"
        f"VideoSettings.setEffectsQuality {q}\r\n"
        f"VideoSettings.setTextureQuality {q}\r\n"
        f"VideoSettings.setTextureFilteringQuality {q}\r\n"
        f"VideoSettings.setResolution {width}x{height}@60Hz\r\n"
        f"VideoSettings.setAntialiasing Off\r\n"
        f"VideoSettings.setViewDistanceScale 1\r\n"
        f"VideoSettings.setVideoOptionScheme {q}\r\n"
    )
    global_con = (
        'GlobalSettings.setDefaultUser "0001"\r\n'
        'GlobalSettings.setNamePrefix ""\r\n'
    )
    profile_con = (
        'LocalProfile.setName "PRBench"\r\n'
        'LocalProfile.setNick "PRBench"\r\n'
        'LocalProfile.setGamespyNick ""\r\n'
        'LocalProfile.setTotalPlayedTime 0\r\n'
        'LocalProfile.setNumTimesLoggedIn 1\r\n'
    )

    for game_dir_name in ("ProjectReality", "Battlefield 2"):
        prof_root = docs_root / game_dir_name / "Profiles"
        for slot in ("Default", "0001"):
            slot_dir = prof_root / slot
            slot_dir.mkdir(parents=True, exist_ok=True)
            vfile = slot_dir / "Video.con"
            vfile.write_text(video_con, encoding="ascii")
            if slot == "0001":
                (slot_dir / "Profile.con").write_text(profile_con, encoding="ascii")
            # Remove minimal General.con if previously seeded: a stub General.con with
            # GeneralSettings.setAutoReady 1 causes PRBF2.exe to exit with code 5 after load.
            gen_file = slot_dir / "General.con"
            if gen_file.is_file() and gen_file.read_text(encoding="ascii", errors="ignore").strip() == "GeneralSettings.setAutoReady 1":
                gen_file.unlink()
        gfile = prof_root / "Global.con"
        if not gfile.exists() or 'setDefaultUser ""' in gfile.read_text(encoding="ascii", errors="ignore"):
            gfile.write_text(global_con, encoding="ascii")


def launch_prbf2(
    args: argparse.Namespace,
    extra_game_args: list[str],
    default_overlay: bool,
) -> int:
    proton = find_proton(args.proton)
    pr_root = Path(args.pr_root).expanduser().resolve()
    compatdata = Path(args.compatdata).expanduser().resolve()
    compatdata.mkdir(parents=True, exist_ok=True)

    staging = Path(args.staging).expanduser() if args.staging else None
    opt_dll = Path(args.opt_dll).expanduser() if getattr(args, "opt_dll", None) else None
    qol_dll = Path(args.qol_dll).expanduser() if getattr(args, "qol_dll", None) else None
    memory_dll = Path(args.memory_dll).expanduser() if getattr(args, "memory_dll", None) else None
    demo_layer = getattr(args, "_demo_layer", None)
    exe_path, mod_path = prepare_runtime(
        pr_root,
        use_hook=not args.no_hook,
        staging_dir=staging,
        demo_layer=demo_layer,
        opt_dll=opt_dll,
        qol_dll=qol_dll,
        memory_dll=memory_dll,
    )

    ensure_native_dx9_dlls(compatdata)
    seed_video_profile(compatdata, args.width, args.height, quality=args.quality)

    out_dir = RESULTS_DIR / args.label
    out_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = str(DEFAULT_STEAM_ROOT)
    env["STEAM_COMPAT_DATA_PATH"] = str(compatdata)
    env["SteamAppId"] = "0"
    env["SteamGameId"] = "0"
    overrides = ["d3dx9_24=n,b", "d3dx9_43=n,b", "d3dcompiler_43=n,b"]
    if not args.no_hook:
        overrides.insert(0, "d3d9=n,b")
    env["WINEDLLOVERRIDES"] = ";".join(overrides)
    if args.wined3d:
        env["PROTON_USE_WINED3D"] = "1"
    if args.dxvk_hud:
        env["DXVK_HUD"] = args.dxvk_hud

    overlay_on = default_overlay
    if args.overlay is not None:
        overlay_on = args.overlay

    env["PRBENCH_OVERLAY"] = "1" if overlay_on else "0"
    env["PRBENCH_CPU_PROFILE"] = "1" if getattr(args, "cpu_profile", False) else "0"
    env["PRBENCH_LOAD_PROFILE"] = "1" if getattr(args, "load_profile", False) else "0"
    env["PRBENCH_LAUNCH_EPOCH_MS"] = str(int(time.time() * 1000))
    if opt_dll is not None:
        env["PRBENCH_OPT_DLL"] = to_wine_path(RUNTIME_DIR / "pr_opti.dll")
    opt_flags = getattr(args, "opt_flags", None)
    if opt_flags:
        env["PR_OPTI_FLAGS"] = opt_flags
    if qol_dll is not None:
        env["PRBENCH_QOL_DLL"] = to_wine_path(RUNTIME_DIR / "pr_qol.dll")
    qol_flags = getattr(args, "qol_flags", None)
    if qol_flags:
        env["PR_QOL_FLAGS"] = qol_flags
    env["PRBENCH_AUTO_JOIN"] = "1" if getattr(args, "auto_join", False) else "0"
    hide_hud = getattr(args, "hide_hud", None)
    if hide_hud is None:
        hide_hud = bool(getattr(args, "video_out", None))
    env["PRBENCH_HIDE_HUD"] = "1" if hide_hud else "0"
    hide_cursor = getattr(args, "hide_cursor", None)
    if hide_cursor is None:
        hide_cursor = bool(hide_hud or getattr(args, "auto_join", False))
    env["PRBENCH_HIDE_CURSOR"] = "1" if hide_cursor else "0"
    env["PRBENCH_AUTO_RECORD"] = "0" if args.no_auto_record else "1"
    env["PRBENCH_WARMUP_FRAMES"] = str(args.warmup_frames)
    env["PRBENCH_SKIP_RENDER_FRAMES"] = str(getattr(args, "skip_render_frames", 0) or 0)
    env["PRBENCH_MAX_FRAMES"] = str(args.max_frames)
    env["PRBENCH_MIN_3D_DC"] = str(args.min_3d_dc)
    env["PRBENCH_OUT_DIR"] = to_wine_path(out_dir)
    env["PRBENCH_LABEL"] = args.label
    if args.baseline:
        env["PRBENCH_BASELINE"] = to_wine_path(Path(args.baseline))
    if args.screenshot_frames:
        env["PRBENCH_SCREENSHOT_FRAMES"] = args.screenshot_frames

    video_out_arg = getattr(args, "video_out", None)
    fifo_path: Path | None = None
    ffmpeg_proc: subprocess.Popen[bytes] | None = None
    if video_out_arg:
        video_out_path = Path(video_out_arg).expanduser().resolve()
        video_out_path.parent.mkdir(parents=True, exist_ok=True)
        fifo_path = out_dir / "prbench_video.raw.fifo"
        if fifo_path.exists():
            fifo_path.unlink()
        os.mkfifo(fifo_path)
        vid_fps = int(getattr(args, "fps", 60) or 60)
        vid_enc = getattr(args, "video_encoder", "nvenc")
        vid_crf = str(getattr(args, "video_crf", 14))
        if vid_enc == "nvenc":
            vcodec_args = [
                "-c:v", "h264_nvenc",
                "-preset", "p6",
                "-tune", "hq",
                "-rc", "vbr",
                "-cq", vid_crf,
                "-b:v", "0",
                "-spatial-aq", "1",
                "-temporal-aq", "1",
            ]
        else:
            vcodec_args = [
                "-c:v", "libx264",
                "-crf", vid_crf,
                "-preset", "fast",
            ]
        ffmpeg_cmd = [
            "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
            "-f", "rawvideo",
            "-pix_fmt", "bgr0",
            "-s", f"{args.width}x{args.height}",
            "-r", str(vid_fps),
            "-i", str(fifo_path),
            *vcodec_args,
            "-pix_fmt", "yuv420p",
            "-movflags", "+faststart",
            str(video_out_path),
        ]
        print(f"[prbench] Video   : {video_out_path} ({args.width}x{args.height} @ {vid_fps} fps via FIFO, {vid_enc} q={vid_crf})")
        ffmpeg_proc = subprocess.Popen(ffmpeg_cmd)
        env["PRBENCH_VIDEO_OUT"] = to_wine_path(fifo_path)

    game_cmd = [
        str(proton),
        "run",
        str(exe_path),
        "+modPath", mod_path,
        "+multi", "1",
        "+restart", "1",
        "+fullscreen", "1" if args.fullscreen else "0",
        "+szx", str(args.width),
        "+szy", str(args.height),
    ]
    if args.no_sound:
        game_cmd += ["+noSound", "1"]
    game_cmd += extra_game_args

    print(f"[prbench] Proton  : {proton}")
    print(f"[prbench] Prefix  : {compatdata}")
    print(f"[prbench] ModPath : {mod_path}")
    print(f"[prbench] Output  : {out_dir}")
    print(f"[prbench] Overlay : {'ON' if overlay_on else 'OFF (zero-overhead)'}")
    print(f"[prbench] Launch  : {' '.join(game_cmd)}")

    try:
        proc = subprocess.run(game_cmd, cwd=str(RUNTIME_DIR), env=env)
    finally:
        if ffmpeg_proc is not None:
            try:
                ffmpeg_proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                # If PRBF2 exited before opening the FIFO, unblock ffmpeg cleanly
                ffmpeg_proc.terminate()
                try:
                    ffmpeg_proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    ffmpeg_proc.kill()
            if fifo_path is not None and fifo_path.exists():
                fifo_path.unlink()

    # Seed profile if this was the very first prefix initialization
    seed_video_profile(compatdata, args.width, args.height, quality=args.quality)

    summary_path = out_dir / "prbench_summary.json"
    if summary_path.is_file():
        print("\n[prbench] Run summary:")
        print_summary(json.loads(summary_path.read_text(encoding="utf-8")))
    load_log = out_dir / "prbench_load.log"
    if load_log.is_file():
        print("\n[prbench] Load profile:")
        print(load_log.read_text(encoding="utf-8", errors="ignore").rstrip())
    return proc.returncode


def print_summary(s: dict[str, Any]) -> None:
    print(f"  Label            : {s.get('label', '?')}")
    print(f"  Frames           : {s.get('frames', 0)} ({s.get('total_sec', 0):.2f}s)")
    print(f"  FPS (avg/1%/0.1%): {s.get('avg_fps', 0):.1f} / {s.get('p1_low_fps', 0):.1f} / {s.get('p01_low_fps', 0):.1f}")
    print(f"  Frame ms (avg/p99): {s.get('avg_frame_ms', 0):.2f} ms / {s.get('p99_frame_ms', 0):.2f} ms")
    print(f"  CPU / GPU ms     : {s.get('avg_cpu_submit_ms', 0):.2f} ms / {s.get('avg_gpu_ms', -1):.2f} ms")
    print(f"  Draw Calls (avg/max): {s.get('avg_draw_calls', 0):.0f} / {s.get('max_draw_calls', 0):.0f}  (BB: {s.get('avg_backbuffer_dcs', 0):.0f}, Off: {s.get('avg_offscreen_dcs', 0):.0f})")
    print(f"  Triangles / T/DC : {s.get('avg_triangles', 0)/1000.0:.1f}K  ({s.get('avg_tris_per_dc', 0):.1f} tris/DC)")
    print(f"  Unique Tex / Sh  : {s.get('avg_unique_textures', 0):.0f} tex  |  {s.get('avg_shader_switches', 0):.0f} shader switches")
    print(f"  Created VRAM     : Tex {s.get('created_tex_mb', 0):.1f} MB  |  Geom {s.get('created_geom_mb', 0):.1f} MB")
    cpu_cats = s.get("cpu_categories")
    if cpu_cats:
        cat_str = " | ".join(f"{c['category']} {c['avg_ms']:.2f}ms ({c['frame_pct']:.1f}%)" for c in cpu_cats)
        print(f"  CPU Categories   : {cat_str}")
    cpu_subs = s.get("cpu_subsystems")
    if cpu_subs:
        print(f"  Top CPU Subsystems (hooks={s.get('cpu_hooks_installed', 0)}):")
        for r in cpu_subs[:12]:
            print(
                f"    {r['name']:28s} [{r['category']:10s}] "
                f"self={r['avg_self_ms']:6.3f}ms ({r['self_pct']:4.1f}%)  "
                f"incl={r['avg_incl_ms']:6.3f}ms  "
                f"max={r['max_frame_incl_ms']:6.2f}ms  "
                f"calls/f={r['calls_per_frame']:.2f}"
            )


def cmd_build(args: argparse.Namespace) -> int:
    ensure_dll_built(force=True)
    return 0


def cmd_run(args: argparse.Namespace) -> int:
    extra = [
        "+hostServer", "1",
        "+loadLevel", args.map,
        "+gameMode", args.gamemode,
        "+maxPlayers", str(args.max_players),
    ]
    if args.player_name:
        extra += ["+playerName", args.player_name]
    return launch_prbf2(args, extra, default_overlay=True)


def cmd_timedemo(args: argparse.Namespace) -> int:
    if getattr(args, "hotzone", None):
        hz_path = Path(args.hotzone).expanduser().resolve()
        hz = json.loads(hz_path.read_text(encoding="utf-8"))

        def _resolve_hz_path(raw: str) -> str:
            p = Path(raw).expanduser()
            if p.is_absolute():
                return str(p)
            for base in (REPO_ROOT, hz_path.parent):
                cand = (base / p).resolve()
                if cand.exists():
                    return str(cand)
            return str((REPO_ROOT / p).resolve())

        if not args.demo:
            args.demo = _resolve_hz_path(hz["demo"]["demo_path"])
        if not args.cam:
            args.cam = _resolve_hz_path(hz["cam"]["cam_path"])
        args.sync_camera = True
        fps_scale = float(args.fps) / 30.0
        if not args.skip_render_frames:
            args.skip_render_frames = int(round(int(hz.get("skip_ticks_to_cam", 0)) * fps_scale))
        if args.warmup_frames == 30:
            # Default 5s (150 ticks at 30Hz) full-render pre-roll matching analyze_demo.py
            args.warmup_frames = int(round(150 * fps_scale))
        if args.max_frames == 0:
            cam_samples = int(round(int(hz["cam"]["samples"]) * fps_scale))
            args.max_frames = max(300, cam_samples - args.warmup_frames - int(round(15 * fps_scale)))
        print(
            f"[prbench] Hotzone loaded: {hz_path.name} "
            f"(fps={args.fps}, skip_render={args.skip_render_frames}, warmup={args.warmup_frames}, max_frames={args.max_frames})"
        )

    if not args.demo:
        raise ValueError("Must pass --demo or --hotzone")

    demo_src = Path(args.demo).expanduser().resolve()
    if not demo_src.is_file():
        raise FileNotFoundError(f"Demo file not found: {demo_src}")

    RUNTIME_DIR.mkdir(parents=True, exist_ok=True)
    demos_dir = RUNTIME_DIR / "demos"
    demos_dir.mkdir(exist_ok=True)
    demo_dst = demos_dir / demo_src.name
    _link_or_copy(demo_src, demo_dst, copy=False)

    cam_line = "demo.cameraMode user\r\n"
    if args.cam:
        cam_src = Path(args.cam).expanduser().resolve()
        if not cam_src.is_file():
            raise FileNotFoundError(f"Camera track not found: {cam_src}")
        cam_dst = demos_dir / cam_src.name
        _link_or_copy(cam_src, cam_dst, copy=False)
        cam_line = (
            "demo.cameraMode playback\r\n"
            f"demo.cameraFile demos/{cam_src.name}\r\n"
        )

    sync_cam = 1 if getattr(args, "sync_camera", False) else 0
    con_path = RUNTIME_DIR / "demos" / f"prbench_{args.label}.con"
    con_text = (
        "demo.demoMode playback\r\n"
        f"demo.demoFile demos/{demo_src.name}\r\n"
        f"{cam_line}"
        f"demo.renderWidth {args.width}\r\n"
        f"demo.renderHeight {args.height}\r\n"
        f"demo.renderFps {args.fps}\r\n"
        f"demo.renderFieldOfView {args.fov}\r\n"
        f"demo.syncCameraAndDemo {sync_cam}\r\n"
        "demo.timedemo 1\r\n"
    )
    con_path.write_text(con_text, encoding="ascii")

    extra_args = ["+demo", f"demos/{con_path.name}"]
    gm = getattr(args, "gamemode", None)
    mp = getattr(args, "max_players", 0)
    if not gm or not mp:
        import re
        m = re.search(r"_(gpm_[a-z0-9]+)_(\d+)(?:\.bf2demo)?$", demo_src.name, re.I)
        if m:
            if not gm:
                gm = m.group(1).lower()
            if not mp:
                mp = int(m.group(2))
    if gm and mp and mp > 0:
        args._demo_layer = (gm, mp)

    args.auto_join = True
    rc = launch_prbf2(args, extra_args, default_overlay=False)

    # Copy BF2's native timedemo outputs into bench/results/<label>/ if written
    out_dir = RESULTS_DIR / args.label
    for native_name in ("timedemo_report.txt", "timedemo_frametimes.csv"):
        src_native = RUNTIME_DIR / native_name
        if src_native.is_file():
            shutil.copy2(src_native, out_dir / native_name)
    return rc


def euler_deg_to_quat(yaw_deg: float, pitch_deg: float, roll_deg: float = 0.0) -> tuple[float, float, float, float]:
    """Convert yaw/pitch/roll degrees (Y-up BF2 row-major camera) to (x, y, z, w) quaternion."""
    hy = math.radians(yaw_deg) * 0.5
    hp = math.radians(pitch_deg) * 0.5
    hr = math.radians(roll_deg) * 0.5

    def qmul(a: tuple[float, float, float, float], b: tuple[float, float, float, float]) -> tuple[float, float, float, float]:
        ax, ay, az, aw = a
        bx, by, bz, bw = b
        return (
            aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
            aw * bw - ax * bx - ay * by - az * bz,
        )

    qy = (0.0, math.sin(hy), 0.0, math.cos(hy))
    qx = (math.sin(hp), 0.0, 0.0, math.cos(hp))
    qz = (0.0, 0.0, math.sin(hr), math.cos(hr))
    # Row-major Quat::toMat (OpenBF2): q = qz * qx * qy keeps right.y == 0 (level horizon)
    return qmul(qmul(qz, qx), qy)


def slerp(q0: tuple[float, float, float, float], q1: tuple[float, float, float, float], t: float) -> tuple[float, float, float, float]:
    dot = sum(a * b for a, b in zip(q0, q1))
    if dot < 0.0:
        q1 = tuple(-b for b in q1)  # type: ignore[assignment]
        dot = -dot
    if dot > 0.9995:
        res = tuple(a + t * (b - a) for a, b in zip(q0, q1))
        n = math.sqrt(sum(c * c for c in res))
        return tuple(c / n for c in res)  # type: ignore[return-value]
    theta0 = math.acos(max(-1.0, min(1.0, dot)))
    theta = theta0 * t
    s0 = math.cos(theta) - dot * math.sin(theta) / math.sin(theta0)
    s1 = math.sin(theta) / math.sin(theta0)
    return tuple(s0 * a + s1 * b for a, b in zip(q0, q1))  # type: ignore[return-value]


def cmd_gen_cam(args: argparse.Namespace) -> int:
    """
    Generate a deterministic .bf2cam free-camera track (0x38 bytes/sample at 30 ticks/s)
    matching OpenBF2 DemoSpectatorCamera::CameraUpdate layout.
    Input JSON format:
      [
        {"t": 0.0,  "pos": [0, 35, 0],     "yaw": 0,   "pitch": -10},
        {"t": 10.0, "pos": [200, 35, 100], "yaw": 90,  "pitch": -5}
      ]
    """
    wps = json.loads(Path(args.waypoints).read_text(encoding="utf-8"))
    if len(wps) < 2:
        raise ValueError("Need at least 2 waypoints")
    wps.sort(key=lambda w: float(w["t"]))

    tps = 30
    total_ticks = int(round(float(wps[-1]["t"]) * tps))
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)

    # OpenBF2 CameraUpdate::writeToStream / readFromStream (36 bytes, little-endian):
    # uint32 tick, int32 mode (0 = Mode_FreeFlying, 1 = Mode_FollowPlayer),
    # Quat rotation(x, y, z, w), Vec3 position(x, y, z)
    MODE_FREE = 0
    use_spline = bool(getattr(args, "spline", False))
    buf = bytearray()
    seg = 0
    for tick in range(total_ticks + 1):
        t_sec = tick / float(tps)
        while seg + 1 < len(wps) - 1 and float(wps[seg + 1]["t"]) < t_sec:
            seg += 1
        w0, w1 = wps[seg], wps[seg + 1]
        t0, t1 = float(w0["t"]), float(w1["t"])
        u = 0.0 if t1 <= t0 else max(0.0, min(1.0, (t_sec - t0) / (t1 - t0)))

        if use_spline:
            # Uniform Catmull-Rom spline for continuous, non-stopping cinematic flyover motion
            wm1 = wps[max(0, seg - 1)]["pos"]
            p0 = w0["pos"]
            p1 = w1["pos"]
            wp2 = wps[min(len(wps) - 1, seg + 2)]["pos"]
            u2 = u * u
            u3 = u2 * u
            pos = [
                0.5 * (
                    (2.0 * p0[i])
                    + (-wm1[i] + p1[i]) * u
                    + (2.0 * wm1[i] - 5.0 * p0[i] + 4.0 * p1[i] - wp2[i]) * u2
                    + (-wm1[i] + 3.0 * p0[i] - 3.0 * p1[i] + wp2[i]) * u3
                )
                for i in range(3)
            ]
            u_rot = u
        else:
            # Smoothstep for silky benchmark camera motion
            u_s = u * u * (3.0 - 2.0 * u)
            p0, p1 = w0["pos"], w1["pos"]
            pos = [p0[i] + (p1[i] - p0[i]) * u_s for i in range(3)]
            u_rot = u_s

        q0 = euler_deg_to_quat(float(w0.get("yaw", 0)), float(w0.get("pitch", 0)), float(w0.get("roll", 0)))
        q1 = euler_deg_to_quat(float(w1.get("yaw", 0)), float(w1.get("pitch", 0)), float(w1.get("roll", 0)))
        q = slerp(q0, q1, u_rot)

        buf += struct.pack(
            "<Ii4f3f",
            tick, MODE_FREE,
            q[0], q[1], q[2], q[3],
            pos[0], pos[1], pos[2],
        )

    compressed = zlib.compress(bytes(buf), level=6)
    out_path.write_bytes(compressed)
    print(
        f"[prbench] Wrote {total_ticks + 1} camera samples "
        f"({len(buf)} raw -> {len(compressed)} zlib bytes, {total_ticks / tps:.1f}s) -> {out_path}"
    )
    return 0


def cmd_compare(args: argparse.Namespace) -> int:
    base = json.loads(Path(args.baseline).read_text(encoding="utf-8"))
    cand = json.loads(Path(args.candidate).read_text(encoding="utf-8"))

    rows = [
        ("Avg FPS",            "avg_fps",             True,  "{:.1f}"),
        ("1% Low FPS",         "p1_low_fps",          True,  "{:.1f}"),
        ("0.1% Low FPS",       "p01_low_fps",         True,  "{:.1f}"),
        ("Avg Frame (ms)",     "avg_frame_ms",        False, "{:.2f}"),
        ("p99 Frame (ms)",     "p99_frame_ms",        False, "{:.2f}"),
        ("CPU Submit (ms)",    "avg_cpu_submit_ms",   False, "{:.2f}"),
        ("GPU Time (ms)",      "avg_gpu_ms",          False, "{:.2f}"),
        ("Avg Draw Calls",     "avg_draw_calls",      False, "{:.0f}"),
        ("Max Draw Calls",     "max_draw_calls",      False, "{:.0f}"),
        ("BackBuffer DCs",     "avg_backbuffer_dcs",  False, "{:.0f}"),
        ("Offscreen DCs",      "avg_offscreen_dcs",   False, "{:.0f}"),
        ("Avg Triangles",      "avg_triangles",       False, "{:.0f}"),
        ("Tris / Draw Call",   "avg_tris_per_dc",     True,  "{:.1f}"),
        ("Unique Textures",    "avg_unique_textures", False, "{:.0f}"),
        ("Texture Binds",      "avg_tex_binds",       False, "{:.0f}"),
        ("Shader Switches",    "avg_shader_switches", False, "{:.0f}"),
        ("Created Tex (MB)",   "created_tex_mb",      False, "{:.1f}"),
        ("Created Geom (MB)",  "created_geom_mb",     False, "{:.1f}"),
    ]

    if args.json:
        diff: dict[str, Any] = {
            "baseline": base.get("label", args.baseline),
            "candidate": cand.get("label", args.candidate),
            "metrics": {},
        }
        for name, key, higher_better, _ in rows:
            b, c = float(base.get(key, 0.0)), float(cand.get(key, 0.0))
            pct = ((c - b) / b * 100.0) if abs(b) > 1e-9 else 0.0
            diff["metrics"][key] = {
                "baseline": b,
                "candidate": c,
                "delta": c - b,
                "delta_pct": round(pct, 2),
                "improved": (pct >= 0.0) if higher_better else (pct <= 0.0),
            }
        print(json.dumps(diff, indent=2))
        return 0

    b_lbl = str(base.get("label", "baseline"))
    c_lbl = str(cand.get("label", "candidate"))
    print(f"\nPR:BF2 A/B Benchmark Comparison: {b_lbl}  ->  {c_lbl}")
    print(f"Frames: {base.get('frames', 0)} vs {cand.get('frames', 0)}")
    print("-" * 74)
    print(f"{'Metric':22s} {'Baseline':>12s} {'Candidate':>12s} {'Delta':>12s} {'%':>10s}")
    print("-" * 74)
    for name, key, higher_better, fmt in rows:
        b = float(base.get(key, 0.0))
        c = float(cand.get(key, 0.0))
        if b < 0 and c < 0:
            continue
        delta = c - b
        pct = ((c - b) / b * 100.0) if abs(b) > 1e-9 else 0.0
        tag = "+" if ((pct > 0.5 and higher_better) or (pct < -0.5 and not higher_better)) else (
              "-" if ((pct < -0.5 and higher_better) or (pct > 0.5 and not higher_better)) else " ")
        print(f"{name:22s} {fmt.format(b):>12s} {fmt.format(c):>12s} {delta:+12.2f} {pct:+8.1f}% {tag}")
    print("-" * 74)

    b_subs = {r["name"]: r for r in base.get("cpu_subsystems", [])}
    c_subs = {r["name"]: r for r in cand.get("cpu_subsystems", [])}
    if b_subs and c_subs:
        all_names = sorted(
            set(b_subs.keys()) | set(c_subs.keys()),
            key=lambda n: max(b_subs.get(n, {}).get("avg_self_ms", 0.0), c_subs.get(n, {}).get("avg_self_ms", 0.0)),
            reverse=True,
        )
        print(f"\nCPU Subsystem Self-Time Comparison (ms/frame):")
        print("-" * 78)
        print(f"{'Subsystem':28s} {'Cat':10s} {'Base ms':>9s} {'Cand ms':>9s} {'Delta':>9s} {'%':>8s}")
        print("-" * 78)
        for name in all_names:
            br = b_subs.get(name, {})
            cr = c_subs.get(name, {})
            bms = float(br.get("avg_self_ms", 0.0))
            cms = float(cr.get("avg_self_ms", 0.0))
            if max(bms, cms) < 0.02:
                continue
            cat = str(cr.get("category") or br.get("category") or "")
            d = cms - bms
            pct = ((cms - bms) / bms * 100.0) if bms > 1e-6 else 0.0
            print(f"{name:28s} {cat:10s} {bms:9.3f} {cms:9.3f} {d:+9.3f} {pct:+7.1f}%")
        print("-" * 78)
    return 0


def pad_demo_keepalives(demo_path: Path, max_gap_ticks: int = 30) -> int:
    """
    Inject empty (tick, 0) keepalive frames whenever a .bf2demo has a gap > max_gap_ticks.

    OpenBF2 DemoRecorder::internalReadData (DemoRecorder.cpp:346) teleports WorldPref tick
    forward whenever `frameTick - tick > 100`, which skips the entire .bf2cam track in 1 frame
    on quiet server layers (e.g. skirmish/coop with few ticking vehicles). Empty (tick, 0)
    frames are valid no-op packets (identical to the EOF packet) that keep ticks continuous.
    """
    raw = zlib.decompress(demo_path.read_bytes())
    off = 4  # uint32 version
    for _ in range(3):  # serverName, date, mapName
        ln = struct.unpack_from("<I", raw, off)[0]
        off += 4 + ln
    header = raw[:off]
    frames: list[tuple[int, int, bytes]] = []
    while off + 8 <= len(raw):
        tick, sz = struct.unpack_from("<ii", raw, off)
        off += 8
        if tick == -2:
            frames.append((tick, sz, b""))
            continue
        if sz < 0 or off + sz > len(raw):
            break
        frames.append((tick, sz, raw[off : off + sz]))
        off += sz

    out = bytearray(header)
    last_tick: int | None = None
    injected = 0
    for tick, sz, payload in frames:
        if tick >= 0 and last_tick is not None and (tick - last_tick) > max_gap_ticks:
            t = last_tick + max_gap_ticks
            while t < tick:
                out += struct.pack("<ii", t, 0)
                injected += 1
                t += max_gap_ticks
        out += struct.pack("<ii", tick, sz)
        if tick != -2 and sz > 0:
            out += payload
        if tick >= 0:
            last_tick = tick

    if injected > 0:
        demo_path.write_bytes(zlib.compress(bytes(out), level=6))
    return injected


def cmd_record_demo(args: argparse.Namespace) -> int:
    """Record a genuine .bf2demo for any map headlessly via PRBF2_w32ded.exe (sv.autoRecord 1)."""
    proton = find_proton(args.proton)
    pr_root = Path(args.pr_root).expanduser().resolve()
    compatdata = Path(args.compatdata).expanduser().resolve()
    compatdata.mkdir(parents=True, exist_ok=True)
    prepare_runtime(pr_root, use_hook=False, staging_dir=None)

    # AutoRecorder writes to <modPath>/demos/auto_*.bf2demo. Use a writable overlay mod
    # so retail mods/pr is never mutated.
    rec_mod_dir = RUNTIME_DIR / "mods" / "pr_rec"
    if rec_mod_dir.exists() or rec_mod_dir.is_symlink():
        shutil.rmtree(rec_mod_dir) if rec_mod_dir.is_dir() and not rec_mod_dir.is_symlink() else rec_mod_dir.unlink()
    staging_path = Path(args.staging).expanduser().resolve() if getattr(args, "staging", None) else None
    if staging_path is not None:
        build_overlay_mod(pr_root / "mods" / "pr", staging_path, rec_mod_dir)
        for subname in ("demos", "settings", "python"):
            p = rec_mod_dir / subname
            if p.is_symlink() or p.is_file():
                p.unlink()
            elif p.is_dir():
                shutil.rmtree(p)
    else:
        rec_mod_dir.mkdir(parents=True, exist_ok=True)
        for entry in (pr_root / "mods" / "pr").iterdir():
            if entry.name.lower() in ("demos", "settings", "python"):
                continue
            os.symlink(entry, rec_mod_dir / entry.name)
    demos_dir = rec_mod_dir / "demos"
    demos_dir.mkdir(exist_ok=True)

    # Mirror python/ with RAEnabled = False in realityconfig_admin.py so PRISM doesn't fail on socket bind
    py_src = pr_root / "mods" / "pr" / "python"
    py_dst = rec_mod_dir / "python"
    py_dst.mkdir(exist_ok=True)
    for p_entry in py_src.iterdir():
        if p_entry.name.lower() != "game":
            os.symlink(p_entry, py_dst / p_entry.name)
    game_src = py_src / "game"
    game_dst = py_dst / "game"
    game_dst.mkdir(exist_ok=True)
    for g_entry in game_src.iterdir():
        low = g_entry.name.lower()
        if low in (
            "realityconfig_admin.py",
            "realityconfig_admin.pyc",
            "realityconfig_common.py",
            "realityconfig_common.pyc",
        ):
            continue
        os.symlink(g_entry, game_dst / g_entry.name)
    admin_cfg = (game_src / "realityconfig_admin.py").read_text(encoding="utf-8", errors="ignore")
    admin_cfg = admin_cfg.replace("RAEnabled = True", "RAEnabled = False", 1)
    admin_cfg = admin_cfg.replace("rcon_port = 4712", "rcon_port = 0", 1)
    admin_cfg += (
        "\n\n# --- prbench headless demo recorder hook ---\n"
        "try:\n"
        "    import bf2, host, realitytimer\n"
        "    _prbench_started = [False]\n"
        "    _prbench_stopped = [False]\n"
        "    def _prbench_log(msg):\n"
        "        try:\n"
        "            with open('mods/pr_rec/demos/rec_status.log', 'a') as _f:\n"
        "                _f.write(msg + '\\n')\n"
        "        except Exception:\n"
        "            pass\n"
        "    def _prbench_on_status(status):\n"
        "        _prbench_log('status=%r' % (status,))\n"
        "        if not _prbench_started[0] and status == 1:\n"
        "            _prbench_started[0] = True\n"
        "            res = host.rcon_invoke('demo.recordDemo mods/pr_rec/demos/prbench.bf2demo')\n"
        "            _prbench_log('recordDemo res=%r' % (res,))\n"
        "            def _prbench_stop(*args):\n"
        "                if not _prbench_stopped[0]:\n"
        "                    _prbench_stopped[0] = True\n"
        "                    res2 = host.rcon_invoke('demo.stopRecording')\n"
        "                    _prbench_log('stopRecording res=%r' % (res2,))\n"
        "                    try:\n"
        "                        with open('mods/pr_rec/demos/rec_done.flag', 'w') as _f:\n"
        "                            _f.write('ok\\n')\n"
        "                    except Exception:\n"
        "                        pass\n"
        "                    host.rcon_invoke('quit')\n"
        "            try:\n"
        f"                realitytimer.fireOnce(_prbench_stop, {max(2, int(args.duration))})\n"
        "                _prbench_log('timer armed')\n"
        "            except Exception as _te:\n"
        "                _prbench_log('timer_err=%r' % (_te,))\n"
        "    host.registerGameStatusHandler(_prbench_on_status)\n"
        "except Exception as _e:\n"
        "    try:\n"
        "        with open('mods/pr_rec/demos/rec_status.log', 'a') as _f:\n"
        "            _f.write('hook_err=%r\\n' % (_e,))\n"
        "    except Exception:\n"
        "        pass\n"
    )
    (game_dst / "realityconfig_admin.py").write_text(admin_cfg, encoding="utf-8")

    common_cfg = (game_src / "realityconfig_common.py").read_text(encoding="utf-8", errors="ignore")
    common_cfg = common_cfg.replace("PRROUNDSTARTDELAY = 240", "PRROUNDSTARTDELAY = 1", 1)
    (game_dst / "realityconfig_common.py").write_text(common_cfg, encoding="utf-8")

    # Mirror retail settings/ without symlinking writable logs/databases back to retail
    settings_dst = rec_mod_dir / "settings"
    settings_dst.mkdir(exist_ok=True)
    settings_src = pr_root / "mods" / "pr" / "settings"
    for s_entry in settings_src.iterdir():
        low = s_entry.name.lower()
        if low in ("serversettings.con", "maplist.con") or low.endswith((".log", ".txt")):
            continue
        if low.endswith(".sqlite3"):
            shutil.copy2(s_entry, settings_dst / s_entry.name)
        else:
            os.symlink(s_entry, settings_dst / s_entry.name)

    base_srv = (settings_src / "serversettings.con").read_text(encoding="latin1")
    patched_lines: list[str] = []
    overrides_map = {
        "sv.autorecord": "sv.autoRecord 1",
        "sv.numplayersneededtostart": "sv.numPlayersNeededToStart 0",
        "sv.startdelay": "sv.startDelay 1",
        "sv.autodemoHook".lower(): 'sv.autoDemoHook ""',
        "sv.internet": "sv.internet 0",
        "sv.punkbuster": "sv.punkBuster 0",
        "sv.voipenabled": "sv.voipEnabled 0",
        "sv.serverport": "sv.serverPort 16569",
        "sv.gamespyport": "sv.gameSpyPort 29909",
    }
    for line in base_srv.splitlines():
        key = line.strip().split(" ", 1)[0].lower() if line.strip() else ""
        if key in overrides_map:
            patched_lines.append(overrides_map[key])
        else:
            patched_lines.append(line)
    (settings_dst / "serversettings.con").write_text("\r\n".join(patched_lines) + "\r\n", encoding="latin1")
    gamemode = args.gamemode
    max_players = args.max_players
    if gamemode == "auto" or max_players <= 0:
        auto_mode, auto_size = detect_default_layer(pr_root, args.map)
        if gamemode == "auto":
            gamemode = auto_mode
        if max_players <= 0:
            max_players = auto_size
        print(f"[prbench] Auto-selected default-faction layer: {gamemode} {max_players}")
    (settings_dst / "maplist.con").write_text(
        f"mapList.append {args.map} {gamemode} {max_players}\r\n",
        encoding="ascii",
    )

    env = os.environ.copy()
    env["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = str(DEFAULT_STEAM_ROOT)
    env["STEAM_COMPAT_DATA_PATH"] = str(compatdata)
    env["SteamAppId"] = "0"
    env["SteamGameId"] = "0"

    ded_exe = RUNTIME_DIR / "PRBF2_w32ded.exe"
    cmd = [
        str(proton),
        "run",
        str(ded_exe),
        "+modPath", "mods/pr_rec",
        "+dedicated", "1",
        "+noStatusMonitor", "1",
    ]
    print(f"[prbench] Recording headless .bf2demo for {args.map} via PRBF2_w32ded.exe ...")
    proc = subprocess.Popen(
        cmd,
        cwd=str(RUNTIME_DIR),
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )

    found: Path | None = None
    deadline = time.time() + args.timeout
    rec_start: float | None = None
    done_flag = demos_dir / "rec_done.flag"
    try:
        while time.time() < deadline:
            if done_flag.is_file():
                cur_demos = list(demos_dir.glob("*.bf2demo"))
                if cur_demos:
                    found = max(cur_demos, key=lambda p: p.stat().st_mtime)
                break
            if proc.poll() is not None:
                cur_demos = list(demos_dir.glob("*.bf2demo"))
                if cur_demos:
                    found = max(cur_demos, key=lambda p: p.stat().st_mtime)
                break
            cur_demos = list(demos_dir.glob("*.bf2demo"))
            if cur_demos:
                found = max(cur_demos, key=lambda p: p.stat().st_mtime)
                if rec_start is None:
                    rec_start = time.time()
                    print(f"[prbench] Demo stream created: {found.name} (recording {args.duration}s)...")
            time.sleep(0.5)
    finally:
        if proc.poll() is None:
            try:
                if proc.stdin:
                    proc.stdin.write(b"quit\r\n")
                    proc.stdin.flush()
                proc.wait(timeout=8)
            except Exception:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except Exception:
                    proc.kill()
        # Ensure no stray PRBF2_w32ded.exe wine children survive in the prefix
        wineserver = proton.parent / "files" / "bin" / "wineserver"
        if wineserver.is_file():
            ws_env = env.copy()
            ws_env["WINEPREFIX"] = str(compatdata / "pfx")
            subprocess.run([str(wineserver), "-k"], env=ws_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    if not found or not found.is_file():
        print("[prbench] ERROR: No .bf2demo file was created by PRBF2_w32ded.exe.")
        return 1

    out_path = Path(args.out) if args.out else (BENCH_DIR / "demos" / f"{args.map}.bf2demo")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(found, out_path)
    injected = pad_demo_keepalives(out_path, max_gap_ticks=30)
    pad_note = f", +{injected} keepalives" if injected else ""
    print(f"[prbench] Saved demo ({out_path.stat().st_size:,} bytes{pad_note}) -> {out_path}")
    return 0


def cmd_clean(args: argparse.Namespace) -> int:
    if RUNTIME_DIR.exists():
        shutil.rmtree(RUNTIME_DIR)
        print(f"[prbench] Removed {RUNTIME_DIR}")
    return 0


def add_common_launch_args(p: argparse.ArgumentParser) -> None:
    p.add_argument("--pr-root", default=str(DEFAULT_PR_ROOT), help="Read-only retail PR:BF2 install dir")
    p.add_argument("--proton", default=None, help="Path to Steam Proton binary or folder")
    p.add_argument("--compatdata", default=str(DEFAULT_COMPATDATA), help="Dedicated Proton compatdata prefix")
    p.add_argument("--staging", default=None, help="Staged optimization directory (creates mods/pr_opti overlay)")
    p.add_argument("--label", default="run", help="Output label under bench/results/<label>/")
    p.add_argument("--baseline", default=None, help="Baseline prbench_summary.json for live ImGui delta display")
    p.add_argument("--width", type=int, default=1280, help="Window/render width")
    p.add_argument("--height", type=int, default=720, help="Window/render height")
    p.add_argument("--fullscreen", action="store_true", help="Launch fullscreen (default windowed)")
    p.add_argument("--quality", choices=("low", "medium", "high"), default="high", help="Seeded Video.con preset")
    p.add_argument("--no-sound", action="store_true", help="Pass +noSound 1 (warning: skips PRBF2 native rhooks.dll init!)")
    p.add_argument("--no-hook", action="store_true", help="Run without d3d9.dll metrics hook")
    p.add_argument("--overlay", dest="overlay", action="store_true", default=None, help="Force ImGui overlay ON")
    p.add_argument("--no-overlay", dest="overlay", action="store_false", help="Force ImGui overlay OFF (zero overhead)")
    p.add_argument("--hide-hud", dest="hide_hud", action="store_true", default=None, help="Suppress all in-engine HUD & cursor once 3D starts (default ON with --video-out)")
    p.add_argument("--keep-hud", dest="hide_hud", action="store_false", help="Keep in-engine HUD visible even during --video-out")
    p.add_argument("--hide-cursor", dest="hide_cursor", action="store_true", default=None, help="Suppress BF2 software mouse cursor in-engine (default ON in timedemos)")
    p.add_argument("--keep-cursor", dest="hide_cursor", action="store_false", help="Keep BF2 software mouse cursor visible")
    p.add_argument("--cpu-profile", action="store_true", help="Enable per-subsystem CPU hook profiler (PRBF2.exe + RendDX9.dll)")
    p.add_argument("--load-profile", action="store_true", help="Enable startup & map-load phase timing profiler")
    p.add_argument("--opt-dll", default=None, help="Path to 32-bit runtime optimization DLL (e.g. runtime/build/pr_opti.dll)")
    p.add_argument("--qol-dll", default=None, help="Path to 32-bit client QoL DLL (e.g. runtime/build/pr_qol.dll)")
    p.add_argument("--memory-dll", default=None, help="Path to drop-in replacement 32-bit Memory.dll")
    p.add_argument("--opt-flags", default=None, help="PR_OPTI_FLAGS string passed to runtime optimization DLL")
    p.add_argument("--qol-flags", default=None, help="PR_QOL_FLAGS string passed to client QoL DLL")
    p.add_argument("--no-auto-record", action="store_true", help="Wait for F9 to start recording")
    p.add_argument("--warmup-frames", type=int, default=30, help="3D frames skipped before recording")
    p.add_argument("--max-frames", type=int, default=0, help="Auto-exit after recording N 3D frames (0 = manual exit)")
    p.add_argument("--min-3d-dc", type=int, default=150, help="Draw-call threshold to skip 2D loading screens")
    p.add_argument("--screenshot-frames", default=None, help="Comma-separated recorded frame indices to dump BMP+JSON")
    p.add_argument("--wined3d", action="store_true", help="Use WineD3D instead of DXVK")
    p.add_argument("--dxvk-hud", default=None, help="Optional DXVK_HUD string (e.g. fps,drawcalls)")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="PR:BF2 Steam Proton Benchmark Harness")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Compile 32-bit d3d9.dll ImGui metrics proxy")
    p_build.set_defaults(func=cmd_build)

    p_run = sub.add_parser("run", help="Launch PRBF2.exe directly into a map via Proton")
    add_common_launch_args(p_run)
    p_run.add_argument("--map", default="fallujah_west", help="Level folder name (e.g. fallujah_west)")
    p_run.add_argument("--gamemode", default="gpm_cq", help="Game mode (default gpm_cq)")
    p_run.add_argument("--max-players", type=int, default=64, help="Layer size (16/32/64)")
    p_run.add_argument("--player-name", default="PRBench", help="Player name")
    p_run.set_defaults(func=cmd_run)

    p_td = sub.add_parser("timedemo", help="Run automated menu-less PRBF2 timedemo benchmark")
    add_common_launch_args(p_td)
    p_td.add_argument("--demo", default=None, help="Path to .bf2demo file")
    p_td.add_argument("--cam", default=None, help="Optional .bf2cam camera track")
    p_td.add_argument("--hotzone", default=None, help="Optional *_hotzone.json from analyze_demo.py (auto-wires demo, cam, sync, fast-forward)")
    p_td.add_argument("--sync-camera", action="store_true", help="Set demo.syncCameraAndDemo 1 (use exact world ticks from .bf2cam)")
    p_td.add_argument("--skip-render-frames", type=int, default=0, help="Fast-forward N 3D frames skipping GPU draws/Present before warmup")
    p_td.add_argument("--fps", type=int, default=30, help="Demo target renderFps")
    p_td.add_argument("--fov", type=float, default=85.0, help="Demo FOV in degrees")
    p_td.add_argument("--video-out", default=None, help="Optional MP4 output path for frame-locked raw backbuffer capture")
    p_td.add_argument("--video-encoder", choices=("nvenc", "x264"), default="nvenc", help="Video encoder for --video-out (default nvenc)")
    p_td.add_argument("--video-crf", type=int, default=14, help="CQ/CRF quality for --video-out (default 14)")
    p_td.add_argument("--gamemode", default=None, help="Optional game mode (auto-detected from _gpm_<mode>_<layer> filename)")
    p_td.add_argument("--max-players", type=int, default=0, help="Optional layer size 16/32/64/128 (auto-detected from filename)")
    p_td.set_defaults(func=cmd_timedemo)

    p_cam = sub.add_parser("gen-cam", help="Generate deterministic .bf2cam track from JSON waypoints")
    p_cam.add_argument("--waypoints", required=True, help="JSON waypoint file")
    p_cam.add_argument("--out", required=True, help="Output .bf2cam path")
    p_cam.add_argument("--spline", action="store_true", help="Use continuous Catmull-Rom spline instead of per-segment smoothstep")
    p_cam.set_defaults(func=cmd_gen_cam)

    p_cmp = sub.add_parser("compare", help="Compare baseline vs candidate prbench_summary.json")
    p_cmp.add_argument("baseline", help="Baseline prbench_summary.json")
    p_cmp.add_argument("candidate", help="Candidate prbench_summary.json")
    p_cmp.add_argument("--json", action="store_true", help="Output comparison as JSON")
    p_cmp.set_defaults(func=cmd_compare)

    p_rec = sub.add_parser("record-demo", help="Headlessly record a .bf2demo for any map via PRBF2_w32ded.exe")
    p_rec.add_argument("--map", required=True, help="Level folder name (e.g. fallujah_west)")
    p_rec.add_argument("--gamemode", default="auto", help="Game mode (default: auto-detect default-faction layer)")
    p_rec.add_argument("--max-players", type=int, default=0, help="Layer size 16/32/64/128 (default: 0 = auto)")
    p_rec.add_argument("--duration", type=int, default=15, help="Seconds of demo data to record")
    p_rec.add_argument("--timeout", type=int, default=90, help="Max total wait seconds")
    p_rec.add_argument("--out", default=None, help="Output .bf2demo path (default bench/demos/<map>.bf2demo)")
    p_rec.add_argument("--staging", default=None, help="Optional staged optimization directory to record demo against")
    p_rec.add_argument("--pr-root", default=str(DEFAULT_PR_ROOT), help="Read-only retail PR:BF2 install dir")
    p_rec.add_argument("--proton", default=None, help="Path to Steam Proton binary or folder")
    p_rec.add_argument("--compatdata", default=str(DEFAULT_COMPATDATA), help="Dedicated Proton compatdata prefix")
    p_rec.set_defaults(func=cmd_record_demo)

    p_cln = sub.add_parser("clean", help="Remove temporary bench/runtime shadow directory")
    p_cln.set_defaults(func=cmd_clean)

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
