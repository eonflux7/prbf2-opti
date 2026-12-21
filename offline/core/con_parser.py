"""Lossless line-oriented parser and surgical patcher for BF2 .con / .tweak / .cfg files."""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(slots=True)
class ConLine:
    """A single line in a BF2 config file, preserving raw text and line endings."""

    raw: str
    eol: str = "\r\n"

    @property
    def stripped(self) -> str:
        return self.raw.strip()

    @property
    def is_comment_or_blank(self) -> bool:
        s = self.stripped.lower()
        return not s or s.startswith("rem ") or s == "rem" or s.startswith("//")

    @property
    def command(self) -> str:
        """Lowercased first whitespace-delimited token, or empty string for comments/blanks."""
        if self.is_comment_or_blank:
            return ""
        return self.stripped.split(None, 1)[0].lower()

    @property
    def args(self) -> list[str]:
        if self.is_comment_or_blank:
            return []
        parts = self.stripped.split()
        return parts[1:]


class ConDocument:
    """Lossless representation of a BF2 .con / .tweak / .cfg file."""

    def __init__(self, lines: list[ConLine], default_eol: str = "\r\n") -> None:
        self.lines = lines
        self.default_eol = default_eol
        self.modified = False

    @classmethod
    def from_bytes(cls, data: bytes) -> ConDocument:
        text = data.decode("latin-1")
        default_eol = "\r\n" if "\r\n" in text else "\n"
        lines: list[ConLine] = []
        for raw_line in text.splitlines(keepends=True):
            if raw_line.endswith("\r\n"):
                lines.append(ConLine(raw_line[:-2], "\r\n"))
            elif raw_line.endswith("\n"):
                lines.append(ConLine(raw_line[:-1], "\n"))
            else:
                lines.append(ConLine(raw_line, ""))
        return cls(lines, default_eol=default_eol)

    def to_bytes(self) -> bytes:
        return "".join(f"{line.raw}{line.eol}" for line in self.lines).encode("latin-1")

    def find_command(self, cmd: str) -> list[int]:
        """Return indices of all non-comment lines matching ``cmd`` (case-insensitive)."""
        target = cmd.lower()
        return [i for i, line in enumerate(self.lines) if line.command == target]

    def set_or_append(self, cmd: str, value: str) -> bool:
        """Update all occurrences of ``cmd`` to ``f'{cmd} {value}'``, or append if absent."""
        new_raw = f"{cmd} {value}".strip()
        indices = self.find_command(cmd)
        if not indices:
            if self.lines and self.lines[-1].eol == "":
                self.lines[-1].eol = self.default_eol
            self.lines.append(ConLine(new_raw, self.default_eol))
            self.modified = True
            return True

        changed = False
        for idx in indices:
            if self.lines[idx].raw != new_raw:
                self.lines[idx].raw = new_raw
                changed = True
        if changed:
            self.modified = True
        return changed
