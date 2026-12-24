"""Append-only telemetry: one JSON line per verifier run into .harness/metrics.jsonl (Mode-B)."""
from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Any

METRICS_RELPATH = ".harness/metrics.jsonl"


def append_metric(repo_root: Path, metric: dict[str, Any]) -> None:
    path = repo_root / METRICS_RELPATH
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        os.write(fd, (json.dumps(metric, sort_keys=True) + "\n").encode("utf-8"))
    finally:
        os.close(fd)
