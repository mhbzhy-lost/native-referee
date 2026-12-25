"""White-box Copy-in project generator: `native-referee init <target_dir> --name <pkg> --prefix <abi>`."""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import stat
from pathlib import Path

REF_ROOT = Path(__file__).resolve().parents[1]
TEMPLATE_DIR = REF_ROOT / "templates" / "cpp-triplatform"
PREFIX_RE = re.compile(r"^[a-z][a-z0-9_]*$")
NAME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9_-]*$")


def _write(path: Path, text: str, executable: bool = False) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    if executable:
        path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def init_project(target: Path, name: str, prefix: str) -> None:
    if not NAME_RE.match(name):
        raise SystemExit(f"ERROR: invalid --name '{name}' (must match ^[A-Za-z][A-Za-z0-9_-]*$)")
    if not PREFIX_RE.match(prefix):
        raise SystemExit(f"ERROR: invalid --prefix '{prefix}' (must match ^[a-z][a-z0-9_]*$)")
    if target.exists() and any(target.iterdir()):
        raise SystemExit(f"ERROR: target directory is not empty: {target}")
    target.mkdir(parents=True, exist_ok=True)
    upper = prefix.upper()
    if TEMPLATE_DIR.is_dir():
        for src in sorted(TEMPLATE_DIR.rglob("*")):
            if src.is_dir() or src.is_symlink():
                continue
            rel_str = (
                src.relative_to(TEMPLATE_DIR)
                .as_posix()
                .replace("__PKG_NAME__", name)
                .replace("__PREFIX_UPPER__", upper)
                .replace("__PREFIX__", prefix)
            )
            dst = target / rel_str
            dst.parent.mkdir(parents=True, exist_ok=True)
            raw = src.read_bytes()
            if b"\x00" in raw:
                dst.write_bytes(raw)
            else:
                try:
                    text = raw.decode("utf-8")
                except UnicodeDecodeError:
                    dst.write_bytes(raw)
                else:
                    text = (
                        text.replace("__PKG_NAME__", name)
                        .replace("__PREFIX_UPPER__", upper)
                        .replace("__PREFIX__", prefix)
                    )
                    dst.write_text(text, encoding="utf-8")
            if os.access(src, os.X_OK):
                dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    # Copy shared test assertion header & minimal rules from template or fixture
    mde_check = REF_ROOT / "fixtures" / "sample_repo" / "tests" / "include" / "mde_check.h"
    if mde_check.is_file() and not (target / "tests" / "include" / "mde_check.h").is_file():
        (target / "tests" / "include").mkdir(parents=True, exist_ok=True)
        shutil.copy2(mde_check, target / "tests" / "include" / "mde_check.h")

    # Ensure host-map symlinks point to AGENTS.md and .claude/skills points to ../.agents/skills
    for link_name in ("CLAUDE.md", "GEMINI.md", "QWEN.md"):
        link = target / link_name
        if not link.exists() and not link.is_symlink():
            link.symlink_to("AGENTS.md")
    claude_dir = target / ".claude"
    claude_dir.mkdir(parents=True, exist_ok=True)
    claude_skills = claude_dir / "skills"
    if not claude_skills.exists() and not claude_skills.is_symlink():
        claude_skills.symlink_to("../.agents/skills")

    # Ensure spec/architecture.json is valid JSON (overwrite check)
    arch = target / "spec" / "architecture.json"
    if arch.is_file():
        json.loads(arch.read_text(encoding="utf-8"))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Initialize a white-box tri-platform native-referee project")
    parser.add_argument("target_dir", help="Destination directory to initialize")
    parser.add_argument("--name", required=True, help="Package / CMake project name (e.g. demo_engine)")
    parser.add_argument("--prefix", required=True, help="ABI / tag prefix (e.g. demo)")
    args = parser.parse_args(argv)
    init_project(Path(args.target_dir).resolve(), args.name, args.prefix)
    print(f"[INIT] created white-box project '{args.name}' (prefix={args.prefix}) at {args.target_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
