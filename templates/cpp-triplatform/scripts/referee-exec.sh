#!/usr/bin/env bash
# Worktree-safe, fail-closed wrapper for the read-only .referee/ submodule.
set -euo pipefail

if [[ $# -lt 1 ]]; then
  echo "usage: scripts/referee-exec.sh <doctor|verify-fast|verify-gate|calibrate> [args...]" >&2
  exit 2
fi
CMD="$1"
shift

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

REF_DIR="$REPO_ROOT/.referee"
if [[ ! -e "$REF_DIR/.git" ]]; then
  COMMON_DIR="$(git rev-parse --git-common-dir)"
  if [[ "$COMMON_DIR" != /* ]]; then
    COMMON_DIR="$REPO_ROOT/$COMMON_DIR"
  fi
  MAIN_REF="$(cd "$COMMON_DIR/.." && pwd)/.referee"
  if [[ -e "$MAIN_REF/.git" ]]; then
    REF_DIR="$MAIN_REF"
  else
    echo "[REFEREE] FAIL: .referee submodule is not initialized" >&2
    echo "  fix_hint: git submodule update --init .referee" >&2
    exit 2
  fi
fi

# Fail closed if the submodule working tree is dirty or hides edits via skip-worktree / assume-unchanged.
if ! SUB_STATUS="$(git -C "$REF_DIR" status --porcelain --untracked-files=all)"; then
  echo "[REFEREE] FAIL: unable to inspect .referee working tree status" >&2
  echo "  fix_hint: git submodule update --init --force .referee" >&2
  exit 2
fi
if [[ -n "$SUB_STATUS" ]]; then
  echo "[REFEREE] FAIL: .referee working tree is dirty (tamper or local edits detected)" >&2
  echo "  fix_hint: git -C \"$REF_DIR\" status && git submodule update --init --force .referee" >&2
  exit 2
fi
if ! HIDDEN_FLAGS="$(git -C "$REF_DIR" ls-files -v | awk '/^[a-zS] / {print $0; exit 0}')"; then
  echo "[REFEREE] FAIL: unable to inspect .referee index flags" >&2
  echo "  fix_hint: git submodule update --init --force .referee" >&2
  exit 2
fi
if [[ -n "$HIDDEN_FLAGS" ]]; then
  echo "[REFEREE] FAIL: .referee contains skip-worktree or assume-unchanged entries ($HIDDEN_FLAGS)" >&2
  echo "  fix_hint: git -C \"$REF_DIR\" update-index --no-skip-worktree --no-assume-unchanged && git submodule update --init --force .referee" >&2
  exit 2
fi

# Fail closed if the submodule HEAD SHA drifts from the gitlink recorded in HEAD (safe on unborn HEAD).
EXPECTED_SHA="$({ git ls-tree HEAD .referee 2>/dev/null || true; } | awk '{print $3}')"
ACTUAL_SHA="$(git -C "$REF_DIR" rev-parse HEAD)"
if [[ -n "$EXPECTED_SHA" && "$EXPECTED_SHA" != "$ACTUAL_SHA" ]]; then
  echo "[REFEREE] FAIL: .referee SHA drift (expected=$EXPECTED_SHA actual=$ACTUAL_SHA)" >&2
  echo "  fix_hint: git submodule update --init .referee" >&2
  exit 2
fi

export PYTHONDONTWRITEBYTECODE=1
exec "$REF_DIR/bin/$CMD" --repo-root "$REPO_ROOT" "$@"
