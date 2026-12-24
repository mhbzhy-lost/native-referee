# Slot ABI shared by the microkernel and every Layer 3 plugin in referee/slots/.
from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
from typing import Literal


@dataclass
class ProbeResult:
    # A tool/environment probe: fix_cmd is printed when ok is False.
    name: str
    ok: bool
    detail: str
    fix_cmd: str = ""


@dataclass
class Violation:
    rule: str
    file: str
    line: int
    message: str
    fix_hint: str = ""


@dataclass
class TargetResult:
    # One built-and-run target (or static rule target); vectors_run is set for a vector file.
    name: str
    ok: bool
    cached: bool
    returncode: int
    duration_sec: float
    stdout: str
    stderr: str
    vectors_run: int | None = None
    vector_file: str | None = None
    error_summary: str = ""
    fix_hint: str = ""
    repro_cmd: str = ""
    deferred: bool = False


@dataclass
class ChangeContext:
    # Everything a slot may know about the change set; slots never shell out to git themselves.
    repo_root: Path
    base_ref: str
    merge_base: str | None
    changed_files: set[str]
    untracked_files: set[str]
    worktree_hash: str
    host_profile: str = "macos-full"


@dataclass(frozen=True)
class SlotManifest:
    slot_id: str
    lane: Literal["fast", "gate"]
    budget_ms: int
    description: str


@dataclass
class SlotOutcome:
    slot_id: str
    elapsed_ms: int
    violations: list[Violation] = field(default_factory=list)
    results: list[TargetResult] = field(default_factory=list)
    probes: list[ProbeResult] = field(default_factory=list)
    budget_exceeded: bool = False
