"""Optimization pass registry and common PassSpec interface."""

from __future__ import annotations

import argparse
from collections.abc import Callable
from dataclasses import dataclass

from offline.core.config import PassReport, RunConfig


@dataclass(frozen=True, slots=True)
class PassSpec:
    """Declarative metadata and entrypoints for an optimization pass."""

    name: str
    milestone: str
    summary: str
    run: Callable[[RunConfig], PassReport]
    add_args: Callable[[argparse.ArgumentParser], None] | None = None


def get_pass_registry() -> dict[str, PassSpec]:
    """Return all registered optimization passes in execution order."""
    from . import (
        bloat_clean,
        config_sweep,
        destr_audit,
        destr_convert,
        field_slice,
        hlod,
        lm_repack,
        mesh_lod,
        occ_gen,
        road_decimate,
        shaders,
        static_batch,
        terrain_prune,
        tweak_sweep,
    )

    specs = (
        shaders.SPEC,
        config_sweep.SPEC,
        tweak_sweep.SPEC,
        bloat_clean.SPEC,
        field_slice.SPEC,
        road_decimate.SPEC,
        occ_gen.SPEC,
        mesh_lod.SPEC,
        static_batch.SPEC,
        lm_repack.SPEC,
        hlod.SPEC,
        terrain_prune.SPEC,
        destr_convert.SPEC,
        destr_audit.SPEC,
    )
    return {spec.name: spec for spec in specs}
