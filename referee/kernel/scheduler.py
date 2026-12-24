# Loads Layer 3 slots, computes the ChangeContext and runs them per lane against warm budgets.
from __future__ import annotations

import hashlib
import importlib.util
import pkgutil
import time
from pathlib import Path

from referee.kernel.contracts import ChangeContext, SlotManifest, SlotOutcome, Violation

SLOT_PREFIX = "slot_"
LANES = ("fast", "gate")


def worktree_hash(repo_root: Path) -> str:
    return hashlib.sha256(str(repo_root.resolve()).encode("utf-8")).hexdigest()[:12]


def _load(path: Path) -> object:
    spec = importlib.util.spec_from_file_location(f"referee.slots.{path.stem}", path)
    if spec is None or spec.loader is None:
        return None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_slots(repo_root: Path, lane: str) -> list[tuple[str, object]]:
    # (slot_name, module) pairs in sorted order; gate runs every slot, fast only fast-lane ones.
    local = repo_root / "referee" / "slots"
    package = local if local.is_dir() else Path(__file__).resolve().parents[1] / "slots"
    if not package.is_dir():
        return []
    loaded: list[tuple[str, object]] = []
    for info in sorted(pkgutil.iter_modules([str(package)]), key=lambda i: i.name):
        if info.ispkg or not info.name.startswith(SLOT_PREFIX):
            continue
        module = _load(package / f"{info.name}.py")
        manifest: SlotManifest | None = getattr(module, "MANIFEST", None)
        if manifest is None or manifest.lane not in LANES:
            continue
        if lane == "fast" and manifest.lane != "fast":
            continue
        loaded.append((info.name[len(SLOT_PREFIX):], module))
    return loaded


def compute_context(repo_root: Path, base_ref: str, merge_base: str | None, changed: set[str],
                    untracked: set[str]) -> ChangeContext:
    return ChangeContext(repo_root, base_ref, merge_base, set(changed), set(untracked),
                         worktree_hash(repo_root))


def run_slot(module: object, ctx: ChangeContext, *, no_cache: bool = False,
             name_filter: str | None = None) -> SlotOutcome:
    # Call the optional run_checks (static) and run_targets (build) entry points of one slot.
    manifest: SlotManifest = getattr(module, "MANIFEST")
    started = time.monotonic()
    outcome = SlotOutcome(slot_id=manifest.slot_id, elapsed_ms=0)
    if callable(getattr(module, "run_checks", None)):
        outcome.violations = list(module.run_checks(ctx))  # type: ignore[attr-defined]
    if callable(getattr(module, "run_targets", None)):
        run_targets = module.run_targets  # type: ignore[attr-defined]
        outcome.results = list(run_targets(ctx, no_cache=no_cache, name_filter=name_filter))
    outcome.elapsed_ms = int((time.monotonic() - started) * 1000)
    outcome.budget_exceeded = outcome.elapsed_ms > manifest.budget_ms
    return outcome


def _crash(slot_id: str, exc: Exception) -> Violation:
    msg = f"slot raised {type(exc).__name__}: {exc}"
    hint = "Fix the slot exception shown; a crashed slot is always a failure."
    return Violation("slot_crash", f"referee/slots/{slot_id}", 1, msg, hint)


def run_lane(repo_root: Path, lane: str, ctx: ChangeContext | None = None, **kwargs: object
             ) -> list[SlotOutcome]:
    # Run every slot active in lane; ctx is derived from an empty change set when omitted.
    if ctx is None:
        ctx = compute_context(repo_root, "HEAD", None, set(), set())
    outcomes: list[SlotOutcome] = []
    for _name, module in load_slots(repo_root, lane):
        slot_id = str(getattr(getattr(module, "MANIFEST", None), "slot_id", "slot"))
        try:
            outcomes.append(run_slot(module, ctx, **kwargs))  # type: ignore[arg-type]
        except Exception as exc:  # a crashing slot is a failure, never a silent skip
            crash = SlotOutcome(slot_id=slot_id, elapsed_ms=0, violations=[_crash(slot_id, exc)])
            outcomes.append(crash)
    return outcomes
