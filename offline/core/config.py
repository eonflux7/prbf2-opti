"""Shared runtime configuration, path resolution, and pass telemetry models."""

from __future__ import annotations

from dataclasses import dataclass, field
import os
from pathlib import Path
from typing import Any

DEFAULT_PR_DIR = Path(os.environ.get("PRBF2_DIR", "mods/pr"))
DEFAULT_OUT_DIR = Path("staging")

PILOT_MAPS: tuple[str, ...] = (
    "fallujah_west",
    "operation_soul_rebel",
    "fields_of_kassel",
    "the_falklands",
    "burning_sands",
)


@dataclass(slots=True)
class RunConfig:
    """Common execution context passed to every optimization pass."""

    pr_dir: Path = DEFAULT_PR_DIR
    out_dir: Path = DEFAULT_OUT_DIR
    maps: tuple[str, ...] = ()  # empty => all discovered maps
    dry_run: bool = True
    verbose: bool = False
    extra: dict[str, Any] = field(default_factory=dict)

    @property
    def levels_dir(self) -> Path:
        return self.pr_dir / "levels"

    @property
    def content_dir(self) -> Path:
        return self.pr_dir / "content"

    def resolve_maps(self) -> list[str]:
        """Return sorted target map names, expanding 'all' or 'pilot'."""
        if not self.maps or "all" in self.maps:
            if not self.levels_dir.is_dir():
                return []
            return sorted(
                p.name
                for p in self.levels_dir.iterdir()
                if p.is_dir() and not p.name.startswith(".")
            )
        resolved: list[str] = []
        for entry in self.maps:
            if entry == "pilot":
                resolved.extend(PILOT_MAPS)
            else:
                resolved.append(entry)
        return list(dict.fromkeys(resolved))


@dataclass(slots=True)
class PassReport:
    """Structured before/after summary returned by an optimization pass."""

    pass_name: str
    status: str = "not_implemented"  # ok | dry_run | skipped | not_implemented | error
    dry_run: bool = True
    files_inspected: int = 0
    files_modified: int = 0
    metrics: dict[str, Any] = field(default_factory=dict)
    warnings: list[str] = field(default_factory=list)
    errors: list[str] = field(default_factory=list)

    def to_dict(self) -> dict[str, Any]:
        return {
            "pass_name": self.pass_name,
            "status": self.status,
            "dry_run": self.dry_run,
            "files_inspected": self.files_inspected,
            "files_modified": self.files_modified,
            "metrics": self.metrics,
            "warnings": self.warnings,
            "errors": self.errors,
        }
