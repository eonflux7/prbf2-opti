"""Wave C.4: Two-phase parallel orchestrator (``cli.py build-all``) for 85-map builds.

Architecture (prevents shared-archive write contention):
- **Phase 1 (Sequential):** Global ``content/*.zip`` passes (``shaders``, ``tweak-sweep``,
  ``mesh-lod``, ``occ-gen``) run once in order.
- **Phase 2 (Parallel ``ProcessPoolExecutor``):** Per-map passes (``config-sweep``,
  ``bloat-clean``, ``field-slice``, ``road-decimate``, ``terrain-prune``, optional
  ``destr-convert``, ``static-batch``, ``lm-repack``, ``hlod``) fan out across a bounded
  worker pool (``--jobs N``). Every worker writes exclusively to ``levels/<map_name>/``.
- **Phase 3 (Sequential):** Runs ``verify.verify_staging`` across the staged output tree
  and writes ``<out>/reports/build_all_report.json``.
"""

from __future__ import annotations

import json
import os
import time
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path
from typing import Any

from offline.core.config import PassReport, RunConfig
from offline.passes import get_pass_registry
from offline.verify import verify_staging

PHASE1_PASSES: tuple[str, ...] = (
    "shaders",
    "tweak-sweep",
    "mesh-lod",
    "occ-gen",
)


def _run_single_map_worker(payload: dict[str, Any]) -> dict[str, Any]:
    """Execute all per-map passes sequentially for one isolated map."""
    t0 = time.monotonic()
    map_name: str = payload["map_name"]
    pr_dir = Path(payload["pr_dir"])
    out_dir = Path(payload["out_dir"])
    dry_run: bool = payload["dry_run"]
    verbose: bool = payload["verbose"]
    enable_destr_convert: bool = payload["destr_convert"]
    collision_mode: str = payload["collision_mode"]
    bake_albedo: bool = payload["bake_albedo"]
    max_map_verts: int = payload["max_map_verts"]

    registry = get_pass_registry()

    plan: list[tuple[str, dict[str, Any]]] = [
        ("config-sweep", {}),
        ("bloat-clean", {}),
        ("field-slice", {}),
        ("road-decimate", {}),
        ("terrain-prune", {}),
    ]
    if enable_destr_convert:
        plan.append(("destr-convert", {}))
    plan.extend(
        [
            (
                "static-batch",
                {
                    "collision_mode": collision_mode,
                    "max_map_verts": max_map_verts,
                },
            ),
            ("lm-repack", {}),
            ("hlod", {"bake_albedo": bake_albedo}),
        ]
    )

    pass_results: dict[str, Any] = {}
    warnings: list[str] = []
    errors: list[str] = []
    files_inspected = 0
    files_modified = 0

    for pname, extra in plan:
        cfg = RunConfig(
            pr_dir=pr_dir,
            out_dir=out_dir,
            maps=(map_name,),
            dry_run=dry_run,
            verbose=verbose,
            extra=extra,
        )
        try:
            rep = registry[pname].run(cfg)
        except Exception as exc:
            errors.append(f"{map_name}/{pname}: {exc}")
            pass_results[pname] = {"status": "error", "error": str(exc)}
            break

        files_inspected += rep.files_inspected
        files_modified += rep.files_modified
        for w in rep.warnings:
            warnings.append(f"{map_name}/{pname}: {w}")
        for e in rep.errors:
            errors.append(f"{map_name}/{pname}: {e}")
        pass_results[pname] = {
            "status": rep.status,
            "files_inspected": rep.files_inspected,
            "files_modified": rep.files_modified,
        }
        if rep.status == "error":
            break

    return {
        "map_name": map_name,
        "status": "error" if errors else ("dry_run" if dry_run else "ok"),
        "elapsed_s": round(time.monotonic() - t0, 2),
        "files_inspected": files_inspected,
        "files_modified": files_modified,
        "passes": pass_results,
        "warnings": warnings,
        "errors": errors,
    }


def run_build_all(cfg: RunConfig) -> PassReport:
    """Execute the full three-phase build pipeline and return an aggregated PassReport."""
    t_start = time.monotonic()
    report = PassReport(pass_name="build-all", dry_run=cfg.dry_run)

    jobs = max(1, int(cfg.extra.get("jobs", min(4, os.cpu_count() or 2))))
    skip_phase1 = bool(cfg.extra.get("skip_phase1", False))
    skip_verify = bool(cfg.extra.get("skip_verify", False))
    enable_destr_convert = bool(cfg.extra.get("destr_convert", False))
    collision_mode = str(cfg.extra.get("collision_mode", "merge"))
    bake_albedo = not bool(cfg.extra.get("no_bake_albedo", False))
    max_map_verts = int(cfg.extra.get("max_map_verts", 12_000_000))

    registry = get_pass_registry()
    maps = cfg.resolve_maps()

    phase1_summary: dict[str, Any] = {}
    phase2_summary: dict[str, Any] = {}
    phase3_summary: dict[str, Any] = {}

    # Phase 1: Sequential shared content/*.zip passes
    if not skip_phase1:
        for pname in PHASE1_PASSES:
            p_t0 = time.monotonic()
            extra: dict[str, Any] = {}
            if pname == "mesh-lod":
                extra = {"gen_unlightmapped_lod1": True, "fix_og_trees": True}
            p_cfg = RunConfig(
                pr_dir=cfg.pr_dir,
                out_dir=cfg.out_dir,
                maps=maps,
                dry_run=cfg.dry_run,
                verbose=cfg.verbose,
                extra=extra,
            )
            rep = registry[pname].run(p_cfg)
            report.files_inspected += rep.files_inspected
            report.files_modified += rep.files_modified
            report.warnings.extend(f"phase1/{pname}: {w}" for w in rep.warnings)
            report.errors.extend(f"phase1/{pname}: {e}" for e in rep.errors)
            phase1_summary[pname] = {
                "status": rep.status,
                "elapsed_s": round(time.monotonic() - p_t0, 2),
                "files_inspected": rep.files_inspected,
                "files_modified": rep.files_modified,
            }
            if rep.status == "error":
                report.status = "error"
                report.metrics = {"phase1": phase1_summary}
                return report

    # Phase 2: Bounded parallel per-map workers
    worker_payloads = [
        {
            "map_name": m,
            "pr_dir": str(cfg.pr_dir),
            "out_dir": str(cfg.out_dir),
            "dry_run": cfg.dry_run,
            "verbose": cfg.verbose,
            "destr_convert": enable_destr_convert,
            "collision_mode": collision_mode,
            "bake_albedo": bake_albedo,
            "max_map_verts": max_map_verts,
        }
        for m in maps
    ]

    if jobs == 1 or len(worker_payloads) <= 1:
        results = [_run_single_map_worker(p) for p in worker_payloads]
    else:
        results = []
        with ProcessPoolExecutor(max_workers=min(jobs, len(worker_payloads))) as pool:
            futs = [pool.submit(_run_single_map_worker, p) for p in worker_payloads]
            for fut in as_completed(futs):
                results.append(fut.result())

    results.sort(key=lambda r: r["map_name"])
    for res in results:
        m = res["map_name"]
        report.files_inspected += res["files_inspected"]
        report.files_modified += res["files_modified"]
        report.warnings.extend(res["warnings"])
        report.errors.extend(res["errors"])
        phase2_summary[m] = {
            "status": res["status"],
            "elapsed_s": res["elapsed_s"],
            "files_modified": res["files_modified"],
            "passes": res["passes"],
        }

    # Phase 3: Verification pass
    if not skip_verify and not cfg.dry_run and not report.errors:
        v_t0 = time.monotonic()
        v_rep = verify_staging(cfg)
        report.warnings.extend(f"verify: {w}" for w in v_rep.warnings)
        report.errors.extend(f"verify: {e}" for e in v_rep.errors)
        phase3_summary = {
            "status": v_rep.status,
            "elapsed_s": round(time.monotonic() - v_t0, 2),
            "files_inspected": v_rep.files_inspected,
            "error_count": len(v_rep.errors),
            "warning_count": len(v_rep.warnings),
        }

    report.status = "error" if report.errors else ("dry_run" if cfg.dry_run else "ok")
    report.metrics = {
        "jobs": jobs,
        "maps_count": len(maps),
        "elapsed_s": round(time.monotonic() - t_start, 2),
        "phase1": phase1_summary,
        "phase2": phase2_summary,
        "phase3": phase3_summary,
    }

    if not cfg.dry_run:
        rep_dir = cfg.out_dir / "reports"
        rep_dir.mkdir(parents=True, exist_ok=True)
        (rep_dir / "build_all_report.json").write_text(
            json.dumps(report.to_dict(), indent=2),
            encoding="utf-8",
        )

    return report
