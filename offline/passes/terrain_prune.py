"""Wave C.2: Terrain multi-pass detail layer pruner & detailmap renormalizer.

Verified against OpenBF2 ``Terrain.cpp`` (L867-955, L1148-1330, L1523-1534) and
``QuadPatch.cpp`` (L181-252, L440-605, L647-707):
- Active per-patch terrain detail passes are pre-compiled as ``QuadPatchDetailLayer``
  records inside ``terraindata.raw`` (``client.zip``), NOT computed at load time.
- Channel mapping in ``QuadPatchDetailLayer::load`` & ``TerrainShader_hi.fxh``:
    ``detailIndex < 3`` -> ``tx%02ix%02i_1.dds``; ``detailIndex >= 3`` -> ``tx%02ix%02i_2.dds``
    ``detailIndex % 3 == 0`` -> Blue (Z), ``1`` -> Green (Y), ``2`` -> Red (X).
- Pruning near-zero noise layers removes entire Terrain D3D9 draw calls per patch (and
  avoids loading ``_2.dds`` when ``maxDetailLayerIndex < 3``), while renormalizing the
  surviving channels across ``_1`` and ``_2`` so terrain patches never darken.
"""

from __future__ import annotations

import argparse
import array
import struct
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.core.dds_atlas import read_dds_dxt1, write_dds_dxt1
from offline.passes import PassSpec

try:
    import numpy as _np
except Exception:  # pragma: no cover
    _np = None  # type: ignore[assignment]

DEFAULT_MAX_ABS_NOISE = 5  # <= 5/255 (~2.0%) max across entire patch
DEFAULT_MAX_MEAN_WEIGHT = 1.0  # <= 1.0/255 (~0.4%) mean across patch
DEFAULT_MAX_PEAK_FRAC = 0.005  # < 0.5% of pixels > 15/255
PEAK_PIXEL_THRESHOLD = 15


@dataclass(slots=True)
class DetailLayerSlice:
    detail_index: int
    index_count: int
    byte_start: int
    byte_end: int


@dataclass(slots=True)
class TerrainPatchInfo:
    grid_x: int
    grid_z: int
    name_x: int
    name_z: int
    layers: list[DetailLayerSlice]


@dataclass(slots=True)
class TerrainRawInfo:
    version: int
    has_version: int
    patch_size: int
    patch_count: int
    detail_count: int
    compact_vertices: int
    detailmap_base: str
    patches: list[TerrainPatchInfo]
    patches_end_offset: int


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--max-abs-noise",
        type=int,
        default=DEFAULT_MAX_ABS_NOISE,
        help=f"Prune any layer whose max pixel value (0-255) is <= this (default: {DEFAULT_MAX_ABS_NOISE}).",
    )
    parser.add_argument(
        "--max-mean-weight",
        type=float,
        default=DEFAULT_MAX_MEAN_WEIGHT,
        help=f"Prune any layer with mean (0-255) <= this and peak fraction < --max-peak-frac (default: {DEFAULT_MAX_MEAN_WEIGHT}).",
    )
    parser.add_argument(
        "--max-peak-frac",
        type=float,
        default=DEFAULT_MAX_PEAK_FRAC,
        help=f"Max fraction of pixels > {PEAK_PIXEL_THRESHOLD}/255 allowed for mean-based pruning (default: {DEFAULT_MAX_PEAK_FRAC}).",
    )


def parse_terrain_raw(data: bytes) -> TerrainRawInfo | None:
    """Parse retail v0x18+ ``terraindata.raw`` header and per-patch ``QuadPatchDetailLayer`` slices.

    Returns ``None`` if the file is pre-0x18 legacy format or malformed.
    """
    n = len(data)
    if n < 128:
        return None
    pos = 0
    ver_u32 = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    ver = ver_u32 & 0xFFFF
    has_ver = (ver_u32 >> 16) & 0xFFFF
    if not has_ver or ver < 0x18:
        return None

    # primaryScale(12) + secondaryScale(12) + word2C(4) + maxH(4) + minH(4)
    pos += 36
    patch_size = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    pos += 1  # subdividePatches
    patch_count = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    pos += 8  # patchDetailmapSize(4) + patchColormapSize(4)
    if patch_size <= 0 or patch_size > 1024 or patch_count <= 0 or patch_count > 64:
        return None

    lines: list[str] = []
    for _ in range(4):
        nl = data.index(b"\n", pos)
        lines.append(data[pos:nl].decode("latin1").strip())
        pos = nl + 1

    # farSideTiling(8) + farTopHi(4) + [farTopLow(4) if ver>=0x17] + farYOff(4) + sun(12) + gi(12) + water(12)
    pos += 8 + 4 + (4 if ver >= 0x17 else 0) + 4 + 36
    detail_count = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    if detail_count > 32:
        return None

    for _ in range(detail_count):
        nl = data.index(b"\n", pos)
        pos = nl + 1
        pos += 18  # planeMap(1) + sideTiling(8) + topTiling(4) + yOffset(4) + envMap(1)

    # loadLodTablesAndBaseGrid
    if ver >= 0x1A:
        # 21 parent records: 19 u32 pairs (152 B) each; 64 leaf records: 3 u32 pairs (24 B) each
        pos += 21 * 152 + 64 * 24
    else:
        pos += 3 * 12

    lod_idx_count = struct.unpack_from("<I", data, pos)[0]
    pos += 4 + 2 * lod_idx_count

    compact = 0
    if ver >= 0x19:
        compact = data[pos]
        pos += 1

    vcount = (patch_size + 1) * (patch_size + 1)
    vstride = 20 if compact else 24
    half = patch_count // 2
    patches: list[TerrainPatchInfo] = []

    for _ in range(patch_count * patch_count):
        if pos + 32 + vstride * vcount > n:
            return None
        gx, gz = struct.unpack_from("<ii", data, pos)
        pos += 32 + vstride * vcount
        layers: list[DetailLayerSlice] = []
        while True:
            if pos + 4 > n:
                return None
            marker = struct.unpack_from("<i", data, pos)[0]
            pos += 4
            if marker == -1:
                break
            lstart = pos - 4
            if pos + 36 > n:
                return None
            didx = struct.unpack_from("<I", data, pos)[0]
            pos += 4 + 12 + 4  # detailIndex + fileVec24(12) + fileInt30(4)
            icount = struct.unpack_from("<I", data, pos)[0]
            pos += 4 + 4 + 4  # indexCount + fileWord0C(4) + fileBytes10(4)
            tcount = struct.unpack_from("<I", data, pos)[0]
            pos += 4 + tcount * 24 + icount * 2
            if pos > n:
                return None
            layers.append(DetailLayerSlice(didx, icount, lstart, pos))

        patches.append(
            TerrainPatchInfo(
                grid_x=gx,
                grid_z=gz,
                name_x=half + gx,
                name_z=half + gz,
                layers=layers,
            )
        )

    return TerrainRawInfo(
        version=ver,
        has_version=has_ver,
        patch_size=patch_size,
        patch_count=patch_count,
        detail_count=detail_count,
        compact_vertices=compact,
        detailmap_base=lines[1],
        patches=patches,
        patches_end_offset=pos,
    )


def _decode_detailmap(dds_bytes: bytes) -> tuple[str, int, int, bytes, Any] | None:
    """Decode a BF2 detailmap DDS into ``(fmt, w, h, header128, rgb_flat_bytes)``.

    Supports uncompressed 16-bit R5G6B5 and DXT1. Returns ``None`` for unsupported formats.
    """
    if len(dds_bytes) < 128 or dds_bytes[:4] != b"DDS ":
        return None
    h, w, _pitch, _depth, mips = struct.unpack_from("<5I", dds_bytes, 12)
    pf_flags, fourcc, bits, rm, gm, bm, _am = struct.unpack_from("<I4s5I", dds_bytes, 80)

    if (pf_flags & 0x40) and bits == 16 and rm == 0xF800 and gm == 0x07E0 and bm == 0x001F:
        expected = 128 + w * h * 2
        if len(dds_bytes) < expected:
            return None
        if _np is not None:
            px = _np.frombuffer(dds_bytes, dtype="<u2", count=w * h, offset=128)
            r = (((px >> 11) & 0x1F) * 255 + 15) // 31
            g = (((px >> 5) & 0x3F) * 255 + 31) // 63
            b = ((px & 0x1F) * 255 + 15) // 31
            rgb = _np.stack([r, g, b], axis=-1).astype(_np.uint8)
            return ("r5g6b5", w, h, dds_bytes[:128], rgb)
        vals = array.array("H")
        vals.frombytes(dds_bytes[128 : 128 + w * h * 2])
        out = bytearray(w * h * 3)
        for i, p in enumerate(vals):
            j = i * 3
            out[j] = (((p >> 11) & 0x1F) * 255 + 15) // 31
            out[j + 1] = (((p >> 5) & 0x3F) * 255 + 31) // 63
            out[j + 2] = ((p & 0x1F) * 255 + 15) // 31
        return ("r5g6b5", w, h, dds_bytes[:128], out)

    if (pf_flags & 0x4) and fourcc == b"DXT1":
        try:
            dw, dh, rgba = read_dds_dxt1(dds_bytes)
        except Exception:
            return None
        if _np is not None:
            arr = _np.frombuffer(rgba, dtype=_np.uint8).reshape(dh * dw, 4)[:, :3].copy()
            return ("dxt1", dw, dh, dds_bytes[:128], arr)
        out = bytearray(dw * dh * 3)
        for i in range(dw * dh):
            out[i * 3 : i * 3 + 3] = rgba[i * 4 : i * 4 + 3]
        return ("dxt1", dw, dh, dds_bytes[:128], out)

    return None


def _encode_detailmap(fmt: str, w: int, h: int, header128: bytes, rgb: Any) -> bytes:
    """Re-encode modified RGB detailmap back into its original DDS format."""
    if fmt == "r5g6b5":
        if _np is not None and isinstance(rgb, _np.ndarray):
            r = (rgb[:, 0].astype(_np.uint16) * 31 + 127) // 255
            g = (rgb[:, 1].astype(_np.uint16) * 63 + 127) // 255
            b = (rgb[:, 2].astype(_np.uint16) * 31 + 127) // 255
            packed = ((r << 11) | (g << 5) | b).astype("<u2")
            return header128 + packed.tobytes()
        vals = array.array("H", [0] * (w * h))
        for i in range(w * h):
            j = i * 3
            r = (rgb[j] * 31 + 127) // 255
            g = (rgb[j + 1] * 63 + 127) // 255
            b = (rgb[j + 2] * 31 + 127) // 255
            vals[i] = (r << 11) | (g << 5) | b
        return header128 + vals.tobytes()

    if fmt == "dxt1":
        if _np is not None and isinstance(rgb, _np.ndarray):
            rgba = _np.empty((w * h, 4), dtype=_np.uint8)
            rgba[:, :3] = rgb
            rgba[:, 3] = 255
            return write_dds_dxt1(w, h, rgba.tobytes(), mipmaps=False)
        rgba_b = bytearray(w * h * 4)
        for i in range(w * h):
            rgba_b[i * 4 : i * 4 + 3] = rgb[i * 3 : i * 3 + 3]
            rgba_b[i * 4 + 3] = 255
        return write_dds_dxt1(w, h, bytes(rgba_b), mipmaps=False)

    raise ValueError(f"Unsupported detailmap format: {fmt}")


def _channel_stats(rgb: Any, ch: int) -> tuple[int, float, float]:
    """Return ``(max_val, mean_val, peak_frac)`` for channel ``ch`` (0=R, 1=G, 2=B)."""
    if _np is not None and isinstance(rgb, _np.ndarray):
        c = rgb[:, ch]
        return int(c.max()), float(c.mean()), float((c > PEAK_PIXEL_THRESHOLD).mean())
    n = len(rgb) // 3
    if n == 0:
        return 0, 0.0, 0.0
    mx = 0
    s = 0
    peaks = 0
    for i in range(ch, len(rgb), 3):
        v = rgb[i]
        if v > mx:
            mx = v
        s += v
        if v > PEAK_PIXEL_THRESHOLD:
            peaks += 1
    return mx, s / n, peaks / n


def _zero_and_renormalize_patch(
    dm1: tuple[str, int, int, bytes, Any] | None,
    dm2: tuple[str, int, int, bytes, Any] | None,
    pruned_indices: set[int],
) -> tuple[bool, bool]:
    """Zero pruned channels and renormalize surviving channels across ``_1`` and ``_2``.

    Returns ``(dm1_modified, dm2_modified)``.
    """
    if not pruned_indices:
        return False, False

    if _np is not None:
        arr1 = dm1[4] if dm1 is not None else None
        arr2 = dm2[4] if dm2 is not None else None
        if arr1 is None and arr2 is None:
            return False, False
        n = arr1.shape[0] if arr1 is not None else arr2.shape[0]
        if arr1 is not None and arr2 is not None and arr1.shape[0] != arr2.shape[0]:
            return False, False

        old_sum = _np.zeros(n, dtype=_np.float32)
        if arr1 is not None:
            old_sum += arr1.sum(axis=1, dtype=_np.float32)
        if arr2 is not None:
            old_sum += arr2.sum(axis=1, dtype=_np.float32)

        mod1 = False
        mod2 = False
        for didx in pruned_indices:
            ch = 2 - (didx % 3)
            if didx < 3 and arr1 is not None:
                arr1[:, ch] = 0
                mod1 = True
            elif didx >= 3 and arr2 is not None:
                arr2[:, ch] = 0
                mod2 = True

        new_sum = _np.zeros(n, dtype=_np.float32)
        if arr1 is not None:
            new_sum += arr1.sum(axis=1, dtype=_np.float32)
        if arr2 is not None:
            new_sum += arr2.sum(axis=1, dtype=_np.float32)

        mask = (old_sum > 0.0) & (new_sum > 0.0) & (new_sum != old_sum)
        if _np.any(mask):
            scale = old_sum[mask] / new_sum[mask]
            if arr1 is not None:
                scaled1 = _np.clip(_np.rint(arr1[mask].astype(_np.float32) * scale[:, None]), 0, 255).astype(_np.uint8)
                arr1[mask] = scaled1
                mod1 = True
            if arr2 is not None:
                scaled2 = _np.clip(_np.rint(arr2[mask].astype(_np.float32) * scale[:, None]), 0, 255).astype(_np.uint8)
                arr2[mask] = scaled2
                mod2 = True
        return mod1, mod2

    # Pure-Python fallback
    b1 = dm1[4] if dm1 is not None else None
    b2 = dm2[4] if dm2 is not None else None
    if b1 is None and b2 is None:
        return False, False
    n = (len(b1) if b1 is not None else len(b2)) // 3
    if b1 is not None and b2 is not None and len(b1) != len(b2):
        return False, False
    mod1 = False
    mod2 = False
    for i in range(n):
        j = i * 3
        old_s = (b1[j] + b1[j + 1] + b1[j + 2] if b1 is not None else 0) + (
            b2[j] + b2[j + 1] + b2[j + 2] if b2 is not None else 0
        )
        for didx in pruned_indices:
            ch = 2 - (didx % 3)
            if didx < 3 and b1 is not None:
                b1[j + ch] = 0
                mod1 = True
            elif didx >= 3 and b2 is not None:
                b2[j + ch] = 0
                mod2 = True
        new_s = (b1[j] + b1[j + 1] + b1[j + 2] if b1 is not None else 0) + (
            b2[j] + b2[j + 1] + b2[j + 2] if b2 is not None else 0
        )
        if old_s > 0 and new_s > 0 and new_s != old_s:
            sc = old_s / new_s
            if b1 is not None:
                for c in range(3):
                    b1[j + c] = min(255, int(round(b1[j + c] * sc)))
                mod1 = True
            if b2 is not None:
                for c in range(3):
                    b2[j + c] = min(255, int(round(b2[j + c] * sc)))
                mod2 = True
    return mod1, mod2


def prune_terrain_raw_and_detailmaps(
    raw_bytes: bytes,
    detailmap_getter: Any,
    *,
    max_abs_noise: int = DEFAULT_MAX_ABS_NOISE,
    max_mean_weight: float = DEFAULT_MAX_MEAN_WEIGHT,
    max_peak_frac: float = DEFAULT_MAX_PEAK_FRAC,
) -> tuple[bytes | None, dict[str, bytes], dict[str, int]]:
    """Prune near-zero ``QuadPatchDetailLayer`` records and renormalize detailmaps.

    ``detailmap_getter(nx, nz, k)`` returns ``(member_name, dds_bytes)`` or ``None``.
    Returns ``(new_raw_bytes_or_None, modified_detailmaps, stats)``.
    """
    info = parse_terrain_raw(raw_bytes)
    if info is None:
        return None, {}, {"total_layers": 0, "pruned_layers": 0, "patches_modified": 0}

    total_layers = sum(len(p.layers) for p in info.patches)
    cut_ranges: list[tuple[int, int]] = []
    modified_dms: dict[str, bytes] = {}
    pruned_layers = 0
    patches_modified = 0
    dm2_dropped_patches = 0

    for patch in info.patches:
        if len(patch.layers) <= 1:
            continue

        dm_entry1 = detailmap_getter(patch.name_x, patch.name_z, 1)
        dm_entry2 = detailmap_getter(patch.name_x, patch.name_z, 2)
        dm1 = _decode_detailmap(dm_entry1[1]) if dm_entry1 is not None else None
        dm2 = _decode_detailmap(dm_entry2[1]) if dm_entry2 is not None else None

        # Evaluate each layer for pruning
        prunable: list[tuple[float, DetailLayerSlice]] = []
        for layer in patch.layers:
            dm = dm1 if layer.detail_index < 3 else dm2
            if dm is None:
                continue
            ch = 2 - (layer.detail_index % 3)
            mx, mean_v, peak_f = _channel_stats(dm[4], ch)
            if mx <= max_abs_noise or (mean_v <= max_mean_weight and peak_f < max_peak_frac):
                prunable.append((mean_v, layer))

        if not prunable:
            continue

        # Never prune the last surviving layer on a patch (keep highest-weight one if all prunable)
        if len(prunable) >= len(patch.layers):
            prunable.sort(key=lambda item: item[0])
            prunable = prunable[: len(patch.layers) - 1]
        if not prunable:
            continue

        had_dm2 = any(l.detail_index >= 3 for l in patch.layers)
        pruned_set = {l.detail_index for _, l in prunable}
        still_has_dm2 = any(l.detail_index >= 3 and l.detail_index not in pruned_set for l in patch.layers)
        if had_dm2 and not still_has_dm2:
            dm2_dropped_patches += 1

        mod1, mod2 = _zero_and_renormalize_patch(dm1, dm2, pruned_set)
        if mod1 and dm1 is not None and dm_entry1 is not None:
            modified_dms[dm_entry1[0]] = _encode_detailmap(dm1[0], dm1[1], dm1[2], dm1[3], dm1[4])
        if mod2 and dm2 is not None and dm_entry2 is not None:
            modified_dms[dm_entry2[0]] = _encode_detailmap(dm2[0], dm2[1], dm2[2], dm2[3], dm2[4])

        for _, layer in prunable:
            cut_ranges.append((layer.byte_start, layer.byte_end))
        pruned_layers += len(prunable)
        patches_modified += 1

    if not cut_ranges:
        return None, {}, {
            "total_layers": total_layers,
            "pruned_layers": 0,
            "patches_modified": 0,
            "dm2_dropped_patches": 0,
        }

    # Splice out pruned layer byte ranges while keeping all surrounding bytes exact
    cut_ranges.sort()
    chunks: list[bytes] = []
    cursor = 0
    for s, e in cut_ranges:
        chunks.append(raw_bytes[cursor:s])
        cursor = e
    chunks.append(raw_bytes[cursor:])
    new_raw = b"".join(chunks)

    # Self-verify rebuilt terraindata.raw structure before returning
    verify_info = parse_terrain_raw(new_raw)
    if verify_info is None or sum(len(p.layers) for p in verify_info.patches) != (total_layers - pruned_layers):
        raise RuntimeError("Rebuilt terraindata.raw failed structural self-verification")

    return new_raw, modified_dms, {
        "total_layers": total_layers,
        "pruned_layers": pruned_layers,
        "patches_modified": patches_modified,
        "dm2_dropped_patches": dm2_dropped_patches,
    }


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="terrain-prune", dry_run=cfg.dry_run)
    max_abs_noise = int(cfg.extra.get("max_abs_noise", DEFAULT_MAX_ABS_NOISE))
    max_mean_weight = float(cfg.extra.get("max_mean_weight", DEFAULT_MAX_MEAN_WEIGHT))
    max_peak_frac = float(cfg.extra.get("max_peak_frac", DEFAULT_MAX_PEAK_FRAC))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    maps = cfg.resolve_maps()

    total_layers = 0
    total_pruned = 0
    total_patches_mod = 0
    total_dm2_dropped = 0
    maps_modified = 0
    per_map: dict[str, dict[str, int]] = {}

    for map_name in maps:
        cli_rel = Path("levels") / map_name / "client.zip"
        cli_path = stager.source_path(cli_rel)
        if not cli_path.is_file():
            continue

        with zipfile.ZipFile(cli_path, "r") as zcli:
            namemap = {normalize_vfs_path(n): n for n in zcli.namelist()}
            raw_member = namemap.get("terraindata.raw")
            if raw_member is None:
                continue
            report.files_inspected += 1
            raw_bytes = zcli.read(raw_member)

            def _get_dm(nx: int, nz: int, k: int) -> tuple[str, bytes] | None:
                key = f"detailmaps/tx{nx:02d}x{nz:02d}_{k}.dds"
                orig = namemap.get(key)
                if orig is None:
                    return None
                return orig, zcli.read(orig)

            new_raw, mod_dms, stats = prune_terrain_raw_and_detailmaps(
                raw_bytes,
                _get_dm,
                max_abs_noise=max_abs_noise,
                max_mean_weight=max_mean_weight,
                max_peak_frac=max_peak_frac,
            )

        total_layers += stats["total_layers"]
        total_pruned += stats["pruned_layers"]
        total_patches_mod += stats["patches_modified"]
        total_dm2_dropped += stats.get("dm2_dropped_patches", 0)
        per_map[map_name] = stats

        if new_raw is not None:
            replacements: dict[str, bytes] = {raw_member: new_raw}
            replacements.update(mod_dms)
            stager.write_patched_zip(cli_rel, replacements)
            report.files_modified += len(replacements)
            maps_modified += 1

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "maps_processed": len(per_map),
        "maps_modified": maps_modified,
        "total_detail_layers": total_layers,
        "pruned_detail_layers": total_pruned,
        "patches_modified": total_patches_mod,
        "dm2_dropped_patches": total_dm2_dropped,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="terrain-prune",
    milestone="M3",
    summary="Prune near-zero terrain QuadPatchDetailLayer passes and renormalize detailmaps",
    run=run,
    add_args=add_args,
)
