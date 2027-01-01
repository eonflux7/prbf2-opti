#!/usr/bin/env python3
"""Package runtime DLLs + PR Opti Manager binaries into a GitHub Release directory with manifest.json."""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
from pathlib import Path
import shutil
import tomllib
import zipfile

MANAGED_DLLS = ("pr_opti.dll", "pr_qol.dll", "d3d9.dll")
OPTIONAL_DLLS = ("BF2OpenAL.dll",)
OPTIONAL_TEXT_FILES = ("OpenAL-Soft-COPYING.txt", "OpenAL-Soft-NOTICE.txt")

# Verified retail PR:BF2 v1.9.0.1 binary hashes
DEFAULT_COMPATIBLE_TARGETS = [
    {
        "label": "PR:BF2 v1.9.0.1 (Retail)",
        "prbf2_exe_sha256": "aa27cf11a1f6710109c41fe9894f6fce8491dc1391fe909e9ec89aa7a53c384d",
        "renddx9_dll_sha256": "96d95a5753abd02ce48e8c06f63fe20a8d98353bbc96f39fcfaa9257df210e8e",
    }
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def read_cargo_manager_version(cargo_toml: Path) -> str:
    if not cargo_toml.is_file():
        return ""
    with cargo_toml.open("rb") as f:
        data = tomllib.load(f)
    return str(data.get("package", {}).get("version", "")).strip()


def detect_channel(version: str, channel_arg: str) -> str:
    ch = channel_arg.strip().lower()
    if ch in ("stable", "beta"):
        return ch
    return "beta" if "-" in version else "stable"


def main() -> int:
    ap = argparse.ArgumentParser(description="Build release zip + manifest.json for PR Opti Manager")
    ap.add_argument("--version", default="", help="PR Opti runtime version without leading v (default: read runtime/VERSION)")
    ap.add_argument("--qol-version", default="", help="PR QoL runtime version without leading v (default: read runtime/pr_qol/VERSION)")
    ap.add_argument("--manager-version", default="", help="Manager version without leading v (default: read manager/Cargo.toml)")
    ap.add_argument(
        "--channel",
        default="auto",
        choices=("auto", "stable", "beta"),
        help="Release channel recorded in manifest.json (default: auto-detect 'beta' when version contains '-', else 'stable')",
    )
    ap.add_argument("--repo", default="eonflux7/prbf2-opti", help="GitHub owner/repo slug")
    ap.add_argument("--runtime-dir", default="runtime/build", help="Directory containing built DLLs")
    ap.add_argument("--manager-dist", default="manager/dist", help="Directory containing built manager binaries")
    ap.add_argument("--out", default="dist/release", help="Output directory for release assets")
    ap.add_argument("--notes", default="", help="Short release changelog notes")
    ap.add_argument("--base-url", default="", help="Override asset download base URL (default: GitHub release URL)")
    args = ap.parse_args()

    raw_version = args.version.strip()
    if not raw_version:
        for candidate in (Path(args.runtime_dir) / "version.txt", Path("runtime/VERSION")):
            if candidate.is_file():
                raw_version = candidate.read_text(encoding="utf-8").strip()
                break
    if not raw_version:
        raise SystemExit("Missing --version and no runtime/VERSION or runtime/build/version.txt found")

    version = raw_version.lstrip("vV")
    channel = detect_channel(version, args.channel)
    raw_qol_version = args.qol_version.strip()
    if not raw_qol_version:
        for candidate in (Path(args.runtime_dir) / "qol_version.txt", Path("runtime/pr_qol/VERSION")):
            if candidate.is_file():
                raw_qol_version = candidate.read_text(encoding="utf-8").strip()
                break
    qol_version = (raw_qol_version or "0.1.0").lstrip("vV")
    manager_version = (
        args.manager_version.strip() or read_cargo_manager_version(Path("manager/Cargo.toml")) or version
    ).lstrip("vV")
    tag = f"v{version}"
    runtime_dir = Path(args.runtime_dir)
    manager_dist = Path(args.manager_dist)
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)

    base_url = args.base_url.rstrip("/") if args.base_url else f"https://github.com/{args.repo.strip('/')}/releases/download/{tag}"

    dll_hashes: dict[str, str] = {}
    for dll in MANAGED_DLLS:
        p = runtime_dir / dll
        if not p.is_file():
            raise SystemExit(f"Missing runtime DLL: {p}")
        dll_hashes[dll] = sha256_file(p)
    bundled_optional: list[str] = []
    for dll in OPTIONAL_DLLS:
        p = runtime_dir / dll
        if p.is_file():
            dll_hashes[dll] = sha256_file(p)
            bundled_optional.append(dll)

    zip_name = f"pr-opti-runtime-{tag}.zip"
    zip_path = out_dir / zip_name
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for dll in MANAGED_DLLS:
            zf.write(runtime_dir / dll, arcname=dll)
        for dll in bundled_optional:
            zf.write(runtime_dir / dll, arcname=dll)
        for extra in OPTIONAL_TEXT_FILES:
            ep = runtime_dir / extra
            if ep.is_file():
                zf.write(ep, arcname=extra)
    zip_sha = sha256_file(zip_path)

    # Optionally bundle debug symbols (.pdb / .debug + .map) into a separate developer archive for crash symbolization
    symbols_dir = runtime_dir / "symbols"
    if symbols_dir.is_dir():
        sym_files = sorted(p for p in symbols_dir.iterdir() if p.is_file() and p.suffix in (".pdb", ".debug", ".map"))
        if sym_files:
            sym_zip = out_dir / f"pr-opti-symbols-{tag}.zip"
            with zipfile.ZipFile(sym_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as szf:
                for sf in sym_files:
                    szf.write(sf, arcname=sf.name)

    manager_section: dict[str, dict[str, str]] = {}
    win_src = manager_dist / "pr-opti-manager-windows-x64.exe"
    if win_src.is_file():
        win_dst = out_dir / win_src.name
        shutil.copy2(win_src, win_dst)
        manager_section["windows_x64"] = {
            "version": manager_version,
            "url": f"{base_url}/{win_src.name}",
            "sha256": sha256_file(win_dst),
        }

    lin_src = manager_dist / "pr-opti-manager-linux-x64"
    if lin_src.is_file():
        lin_dst = out_dir / lin_src.name
        shutil.copy2(lin_src, lin_dst)
        manager_section["linux_x64"] = {
            "version": manager_version,
            "url": f"{base_url}/{lin_src.name}",
            "sha256": sha256_file(lin_dst),
        }

    manifest = {
        "schema_version": 1,
        "channel": channel,
        "version": version,
        "qol_version": qol_version,
        "released_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%d"),
        "notes": args.notes or f"PR:BF2 runtime optimization bundle {tag}.",
        "compatible_targets": DEFAULT_COMPATIBLE_TARGETS,
        "runtime": {
            "url": f"{base_url}/{zip_name}",
            "sha256": zip_sha,
            "files": dll_hashes,
        },
        "manager": manager_section or None,
    }

    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    # Write SHA256SUMS.txt for all packaged release files
    checksum_lines = []
    for f in sorted(out_dir.iterdir()):
        if f.is_file() and f.name != "SHA256SUMS.txt":
            checksum_lines.append(f"{sha256_file(f)}  {f.name}")
    (out_dir / "SHA256SUMS.txt").write_text("\n".join(checksum_lines) + "\n", encoding="utf-8")

    print(f"Packaged release {tag} into {out_dir}:")
    for line in checksum_lines:
        print(f"  {line}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
