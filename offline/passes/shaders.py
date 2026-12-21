"""Milestone 1: Safe shader optimizations (dead parallax/TBN guard, crack dedup, gated mountain fetches) + optional depth modes."""

from __future__ import annotations

import argparse
import re
import zipfile
from pathlib import Path

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.passes import PassSpec

SHADERS_ARCHIVE = Path("content/shaders_client.zip")

TERRAIN_ROAD_SHADERS = frozenset(
    {
        "terrainshader_hi.fxh",
        "terrainshader_shared.fxh",
        "roadcompiled.fx",
        "rashaderroad.fx",
    }
)

_VS_LOG_DEPTH_HELPER = """\t/*
\t\tVertex-shader logarithmic depth (restores DX9 Hardware Early-Z/Hi-Z)
\t*/
\tfloat RDepth_ApplyVSLogDepth(float4 HPos)
\t{
\t\treturn (HPos.w > 0.0) ? (saturate(log2(HPos.w + 1.0) * FCoef) * HPos.w) : HPos.z;
\t}
"""

_RE_VS_DEPTH_BLOCK = re.compile(
    r"(?P<indent>[ \t]*)#if\s+PR_LOG_DEPTH(?P<eol>\r?\n)"
    r"(?P<body>[ \t]*[^\r\n]*=\s*Output\.HPos\.w\s*\+\s*1\.0\s*;)(?P<eol2>\r?\n)"
    r"(?P<end_indent>[ \t]*)#endif"
)

_RE_PS_DEPTH_BLOCK = re.compile(
    r"(?P<indent>[ \t]*)#if\s+PR_LOG_DEPTH(?P<eol>\r?\n)"
    r"(?P<body>[ \t]*Output\.Depth\s*=\s*RDepth_ApplyLogarithmicDepth\([^\r\n]*\)\s*;)(?P<eol2>\r?\n)"
    r"(?P<end_indent>[ \t]*)#endif"
)

_RE_STRUCT_DEPTH = re.compile(
    r"(?P<indent>[ \t]*)#if\s+PR_LOG_DEPTH(?P<eol>\r?\n)"
    r"(?P<body>[ \t]*float\s+Depth\s*:\s*DEPTH\s*;)(?P<eol2>\r?\n)"
    r"(?P<end_indent>[ \t]*)#endif"
)

_RE_APPLY_LOG_FN = re.compile(
    r"(float\s+RDepth_ApplyLogarithmicDepth\s*\(\s*float\s+Depth\s*\)\s*\{[^}]*\})",
    re.S,
)

_RE_STM_PARALLAX_BLOCK = re.compile(
    r"(?P<indent>[ \t]*)float3x3\s+WorldTBN\s*=\s*\r?\n"
    r"[ \t]*\{\s*\r?\n"
    r"[ \t]*normalize\(Input\.WorldTangent\),\s*\r?\n"
    r"[ \t]*normalize\(Input\.WorldBinormal\),\s*\r?\n"
    r"[ \t]*normalize\(Input\.WorldNormal\)\s*\r?\n"
    r"[ \t]*\};\s*\r?\n"
    r"(?:\s*//[^\r\n]*\r?\n)*"
    r"[ \t]*float3\s+TanViewDir\s*=\s*normalize\(mul\(WorldTBN,\s*WorldViewDir\)\);\s*\r?\n"
    r"[ \t]*float2\s+ParallaxTex\s*=\s*RPixel_GetParallaxTex\([^\r\n]*\);\s*\r?\n"
    r"(?P<between>.*?)"
    r"[ \t]*#if\s+defined\(_PERPIXEL_\)\s*\r?\n"
    r"[ \t]*float3\s+WorldNormal\s*=\s*GetNormalMap\(Input,\s*ParallaxTex,\s*WorldTBN\);\s*\r?\n"
    r"[ \t]*#else\s*\r?\n"
    r"[ \t]*float3\s+WorldNormal\s*=\s*WorldTBN\[2\];\s*\r?\n"
    r"[ \t]*#endif",
    re.S,
)


def _detect_eol(text: str) -> str:
    return "\r\n" if "\r\n" in text else "\n"


def patch_reality_depth(text: str) -> tuple[str, bool]:
    """Inject RDepth_ApplyVSLogDepth helper into shared/realitydepth.fxh."""
    if "RDepth_ApplyVSLogDepth" in text:
        return text, False
    eol = _detect_eol(text)
    helper = _VS_LOG_DEPTH_HELPER.replace("\n", eol)

    def _repl(m: re.Match[str]) -> str:
        return m.group(1) + eol + eol + helper

    patched, count = _RE_APPLY_LOG_FN.subn(_repl, text, count=1)
    return patched, count > 0


def patch_reality_graphics(text: str) -> tuple[str, bool]:
    """Gate RGraphics_PS2FB.Depth behind PR_USE_PS_LOG_DEPTH so Early-Z is restored."""
    if "PR_USE_PS_LOG_DEPTH" in text:
        return text, False

    def _repl(m: re.Match[str]) -> str:
        return (
            f"{m.group('indent')}#if PR_LOG_DEPTH && defined(PR_USE_PS_LOG_DEPTH){m.group('eol')}"
            f"{m.group('body')}{m.group('eol2')}"
            f"{m.group('end_indent')}#endif"
        )

    patched, count = _RE_STRUCT_DEPTH.subn(_repl, text, count=1)
    return patched, count > 0


def patch_shader_log_depth(text: str) -> tuple[str, int, int]:
    """Convert VS/PS PR_LOG_DEPTH blocks in an .fx/.fxh file to VS-only log depth."""
    vs_count = 0
    ps_count = 0

    def _vs_repl(m: re.Match[str]) -> str:
        nonlocal vs_count
        body = m.group("body")
        if "RDepth_ApplyVSLogDepth" in body:
            return m.group(0)
        vs_count += 1
        body_indent = re.match(r"[ \t]*", body).group(0)  # type: ignore[union-attr]
        eol = m.group("eol")
        return (
            f"{m.group('indent')}#if PR_LOG_DEPTH{eol}"
            f"{body}{eol}"
            f"{body_indent}Output.HPos.z = RDepth_ApplyVSLogDepth(Output.HPos);{m.group('eol2')}"
            f"{m.group('end_indent')}#endif"
        )

    def _ps_repl(m: re.Match[str]) -> str:
        nonlocal ps_count
        ps_count += 1
        return (
            f"{m.group('indent')}#if PR_LOG_DEPTH && defined(PR_USE_PS_LOG_DEPTH){m.group('eol')}"
            f"{m.group('body')}{m.group('eol2')}"
            f"{m.group('end_indent')}#endif"
        )

    out = _RE_VS_DEPTH_BLOCK.sub(_vs_repl, text)
    out = _RE_PS_DEPTH_BLOCK.sub(_ps_repl, out)
    return out, vs_count, ps_count


def patch_stm_dead_parallax(text: str) -> tuple[str, bool]:
    """Guard unused RPixel_GetParallaxTex and redundant tangent/binormal normalizations in RaShaderSTM.fx."""
    if "#if defined(_PERPIXEL_) || _PARALLAXDETAIL_" in text:
        return text, False
    eol = _detect_eol(text)

    def _repl(m: re.Match[str]) -> str:
        ind = m.group("indent")
        between = m.group("between")
        lines = [
            f"{ind}#if defined(_PERPIXEL_) || _PARALLAXDETAIL_",
            f"{ind}\tfloat3x3 WorldTBN =",
            f"{ind}\t{{",
            f"{ind}\t\tnormalize(Input.WorldTangent),",
            f"{ind}\t\tnormalize(Input.WorldBinormal),",
            f"{ind}\t\tnormalize(Input.WorldNormal)",
            f"{ind}\t}};",
            f"{ind}#else",
            f"{ind}\tfloat3 WorldNormalOnly = normalize(Input.WorldNormal);",
            f"{ind}#endif",
            "",
            f"{ind}#if _PARALLAXDETAIL_",
            f"{ind}\tfloat3 TanViewDir = normalize(mul(WorldTBN, WorldViewDir));",
            f"{ind}\tfloat2 ParallaxTex = RPixel_GetParallaxTex(SampleNormalMap, Input.BaseAndDetail.zw, TanViewDir, ParallaxScaleBias.xy * PARALLAX_BIAS);",
            f"{ind}#else",
            f"{ind}\tfloat2 ParallaxTex = Input.BaseAndDetail.zw;",
            f"{ind}#endif",
        ]
        tail = [
            f"{ind}#if defined(_PERPIXEL_)",
            f"{ind}\tfloat3 WorldNormal = GetNormalMap(Input, ParallaxTex, WorldTBN);",
            f"{ind}#elif _PARALLAXDETAIL_",
            f"{ind}\tfloat3 WorldNormal = WorldTBN[2];",
            f"{ind}#else",
            f"{ind}\tfloat3 WorldNormal = WorldNormalOnly;",
            f"{ind}#endif",
        ]
        return eol.join(lines) + eol + between + eol.join(tail)

    patched, count = _RE_STM_PARALLAX_BLOCK.subn(_repl, text, count=1)
    return patched, count > 0


def patch_stm_dedup_crack_sample(text: str) -> tuple[str, bool]:
    """Reuse Crack.a from GetDiffuseMap inside GetNormalMap (eliminates duplicate SampleCrackMap tex2D)."""
    if "out float OutCrackMask" in text:
        return text, False
    eol = _detect_eol(text)
    if (
        "float4 GetDiffuseMap(VS2PS Input, float2 ParallaxTex, out float DiffuseGloss)" not in text
        or "float CrackMask = tex2D(SampleCrackMap, Input.DirtAndCrack.zw).a;" not in text
    ):
        return text, False

    out = text.replace(
        "float4 GetDiffuseMap(VS2PS Input, float2 ParallaxTex, out float DiffuseGloss)",
        "float4 GetDiffuseMap(VS2PS Input, float2 ParallaxTex, out float DiffuseGloss, out float OutCrackMask)",
        1,
    )
    out = out.replace(
        "DiffuseGloss = StaticGloss;",
        f"DiffuseGloss = StaticGloss;{eol}\tOutCrackMask = 0.0;",
        1,
    )
    out = out.replace(
        "Diffuse.rgb = lerp(Diffuse.rgb, Crack.rgb, Crack.a);",
        f"Diffuse.rgb = lerp(Diffuse.rgb, Crack.rgb, Crack.a);{eol}\t\tOutCrackMask = Crack.a;",
        1,
    )
    out = out.replace(
        "float3 GetNormalMap(VS2PS Input, float2 ParallaxTex, float3x3 WorldTBN)",
        "float3 GetNormalMap(VS2PS Input, float2 ParallaxTex, float3x3 WorldTBN, float CrackMaskIn)",
        1,
    )
    out = out.replace(
        "float CrackMask = tex2D(SampleCrackMap, Input.DirtAndCrack.zw).a;",
        f"#if _CRACK_{eol}\t\tfloat CrackMask = CrackMaskIn;{eol}\t#else{eol}\t\tfloat CrackMask = tex2D(SampleCrackMap, Input.DirtAndCrack.zw).a;{eol}\t#endif",
        1,
    )
    out = out.replace(
        "float4 ColorMap = GetDiffuseMap(Input, ParallaxTex, Gloss);",
        f"float CrackMaskVal = 0.0;{eol}\tfloat4 ColorMap = GetDiffuseMap(Input, ParallaxTex, Gloss, CrackMaskVal);",
        1,
    )
    out = out.replace(
        "GetNormalMap(Input, ParallaxTex, WorldTBN);",
        "GetNormalMap(Input, ParallaxTex, WorldTBN, CrackMaskVal);",
        1,
    )
    return out, (out != text)


def patch_terrain_hi_mountain_fetches(text: str) -> tuple[str, bool]:
    """Move XPlaneDetailmap & ZPlaneDetailmap tex2D fetches inside ``if (UseMounten)``.

    Avoids two wasted tri-planar detail texture samples on the ~90% of terrain layers
    that do not use mountain tri-planar projection.
    """
    if "/* opti: gated mountain fetches */" in text:
        return text, False
    eol = _detect_eol(text)
    x_line = f"\t\tfloat4 XPlaneDetailmap = tex2D(SampleTex6_Wrap, Input.XPlaneTex.xy);{eol}"
    z_line = f"\t\tfloat4 ZPlaneDetailmap = tex2D(SampleTex6_Wrap, Input.ZPlaneTex.xy);{eol}"
    branch_hdr = f"\t\tif (UseMounten){eol}\t\t{{{eol}\t\t\tDetailMap += (XPlaneDetailmap * BlendValue.x);{eol}"
    if x_line not in text or z_line not in text or branch_hdr not in text:
        return text, False
    out = text.replace(x_line, "", 1).replace(z_line, "", 1)
    repl_hdr = (
        f"\t\tif (UseMounten) /* opti: gated mountain fetches */{eol}"
        f"\t\t{{{eol}"
        f"\t\t\tfloat4 XPlaneDetailmap = tex2D(SampleTex6_Wrap, Input.XPlaneTex.xy);{eol}"
        f"\t\t\tfloat4 ZPlaneDetailmap = tex2D(SampleTex6_Wrap, Input.ZPlaneTex.xy);{eol}"
        f"\t\t\tDetailMap += (XPlaneDetailmap * BlendValue.x);{eol}"
    )
    out = out.replace(branch_hdr, repl_hdr, 1)
    return out, (out != text)


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--mode",
        choices=("keep-depth", "vs-log-depth", "ps-log-depth-terrain-only"),
        default="keep-depth",
        help=(
            "Depth precision strategy for shaders_client.zip (default: keep-depth, "
            "preserving retail PS log-depth to avoid prone near-plane terrain/floor clipping)."
        ),
    )
    parser.add_argument(
        "--no-strip-dead-parallax",
        action="store_false",
        dest="strip_dead_parallax",
        default=True,
        help="Disable guarding unused RPixel_GetParallaxTex in RaShaderSTM.fx.",
    )


def run(cfg: RunConfig) -> PassReport:
    mode = str(cfg.extra.get("mode", "keep-depth"))
    strip_parallax = bool(cfg.extra.get("strip_dead_parallax", True))

    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    src_zip = stager.source_path(SHADERS_ARCHIVE)
    if not src_zip.is_file():
        return PassReport(
            pass_name="shaders",
            status="error",
            dry_run=cfg.dry_run,
            errors=[f"Missing archive: {src_zip}"],
        )

    replacements: dict[str, bytes] = {}
    files_inspected = 0
    vs_blocks_patched = 0
    ps_blocks_patched = 0
    parallax_stripped = False
    crack_deduped = False
    terrain_mountain_gated = False
    depth_header_patched = False
    graphics_header_patched = False
    terrain_ps_kept = 0
    warnings: list[str] = []

    with zipfile.ZipFile(src_zip, "r") as zf:
        for info in zf.infolist():
            norm = normalize_vfs_path(info.filename)
            if not (norm.endswith(".fx") or norm.endswith(".fxh")):
                continue
            files_inspected += 1
            raw = zf.read(info.filename)
            text = raw.decode("latin-1")
            updated = text

            if mode in ("vs-log-depth", "ps-log-depth-terrain-only"):
                if norm == "shared/realitydepth.fxh":
                    updated, depth_header_patched = patch_reality_depth(updated)
                elif norm == "realitygraphics.fxh":
                    updated, graphics_header_patched = patch_reality_graphics(updated)
                elif mode == "ps-log-depth-terrain-only" and norm in TERRAIN_ROAD_SHADERS:
                    if "PR_USE_PS_LOG_DEPTH" not in updated:
                        eol = _detect_eol(updated)
                        updated = f"#define PR_USE_PS_LOG_DEPTH 1{eol}" + updated
                        terrain_ps_kept += 1
                elif "PR_LOG_DEPTH" in updated:
                    updated, vs_n, ps_n = patch_shader_log_depth(updated)
                    vs_blocks_patched += vs_n
                    ps_blocks_patched += ps_n

            if strip_parallax and norm == "rashaderstm.fx":
                updated, did_strip = patch_stm_dead_parallax(updated)
                parallax_stripped = parallax_stripped or did_strip
                if not did_strip and "#if defined(_PERPIXEL_) || _PARALLAXDETAIL_" not in updated:
                    warnings.append("Failed to match parallax block in rashaderstm.fx")
                updated, did_crack = patch_stm_dedup_crack_sample(updated)
                crack_deduped = crack_deduped or did_crack
            elif norm == "terrainshader_hi.fxh":
                updated, did_mtn = patch_terrain_hi_mountain_fetches(updated)
                terrain_mountain_gated = terrain_mountain_gated or did_mtn

            if updated != text:
                replacements[info.filename] = updated.encode("latin-1")

    if replacements and not cfg.dry_run:
        stager.write_patched_zip(SHADERS_ARCHIVE, replacements)

    return PassReport(
        pass_name="shaders",
        status="dry_run" if cfg.dry_run else "ok",
        dry_run=cfg.dry_run,
        files_inspected=files_inspected,
        files_modified=len(replacements),
        metrics={
            "mode": mode,
            "strip_dead_parallax": strip_parallax,
            "depth_header_patched": depth_header_patched,
            "graphics_header_patched": graphics_header_patched,
            "vs_blocks_patched": vs_blocks_patched,
            "ps_blocks_patched": ps_blocks_patched,
            "terrain_ps_kept": terrain_ps_kept,
            "parallax_and_tbn_guarded": parallax_stripped,
            "crack_sample_deduped": crack_deduped,
            "terrain_mountain_fetches_gated": terrain_mountain_gated,
        },
        warnings=warnings,
    )


SPEC = PassSpec(
    name="shaders",
    milestone="M1",
    summary="Patch shaders_client.zip (dead parallax/TBN guard, crack dedup, gated mountain fetches)",
    run=run,
    add_args=add_args,
)
