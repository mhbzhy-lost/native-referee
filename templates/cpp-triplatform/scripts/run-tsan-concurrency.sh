#!/usr/bin/env bash
# Optional ThreadSanitizer runner for concurrency tests in __PKG_NAME__.
# Pass test stems as arguments (e.g. `scripts/run-tsan-concurrency.sh my_concurrency_test`),
# or let it auto-discover tests/core/*_concurrency_test.cpp.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${__PREFIX_UPPER___TSAN_OUT:-$REPO_ROOT/.harness/build/tsan}"
VECTORS_FILE="${__PREFIX_UPPER___TSAN_VECTORS:-$REPO_ROOT/spec/vectors/chassis_smoke_vectors.json}"

TARGETS=()
if [[ $# -gt 0 ]]; then
  TARGETS=("$@")
else
  shopt -s nullglob
  for f in "$REPO_ROOT"/tests/core/*_concurrency_test.cpp; do
    TARGETS+=("$(basename "$f" .cpp)")
  done
  shopt -u nullglob
fi

if [[ ${#TARGETS[@]} -eq 0 ]]; then
  echo "[TSAN] No *_concurrency_test.cpp targets found; skipping."
  exit 0
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/obj"

CXX="${CXX:-clang++}"
COMMON_FLAGS=(
  -std=c++20 -g -O1 -fsanitize=thread -fno-omit-frame-pointer
  -Wall -Wextra -Werror
  -DMDE_TEST_ALLOC_COUNTERS=1
  -I "$REPO_ROOT/include" -I "$REPO_ROOT/tests/include"
)

echo "[TSAN] compiling core/src/*.cpp..."
CORE_OBJS=()
shopt -s nullglob
for src in "$REPO_ROOT"/core/src/*.cpp; do
  name="$(basename "$src" .cpp)"
  obj="$OUT_DIR/obj/${name}.o"
  "$CXX" "${COMMON_FLAGS[@]}" -c "$src" -o "$obj"
  CORE_OBJS+=("$obj")
done
shopt -u nullglob

PASSED=0
FAILED=0
TSAN_WARNINGS=0

for target in "${TARGETS[@]}"; do
  test_src="$REPO_ROOT/tests/core/${target}.cpp"
  if [[ ! -f "$test_src" ]]; then
    echo "[TSAN] FAIL $target (missing $test_src)"
    FAILED=$((FAILED + 1))
    continue
  fi
  bin="$OUT_DIR/$target"
  echo "[TSAN] build $target"
  "$CXX" "${COMMON_FLAGS[@]}" "${CORE_OBJS[@]}" "$test_src" -o "$bin"
  if [[ "$(uname -s)" == "Darwin" ]]; then
    codesign --force --sign - "$bin" >/dev/null 2>&1
  fi
  log="$OUT_DIR/${target}.log"
  run_args=()
  if [[ -f "$VECTORS_FILE" ]]; then
    run_args=("$VECTORS_FILE")
  fi
  if TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" "$bin" "${run_args[@]}" >"$log" 2>&1; then
    if grep -qE "ThreadSanitizer:|WARNING: ThreadSanitizer" "$log"; then
      echo "[TSAN] FAIL $target (TSan warning detected)"
      grep -m 20 -E "ThreadSanitizer:|SUMMARY:" "$log" || true
      TSAN_WARNINGS=$((TSAN_WARNINGS + 1))
      FAILED=$((FAILED + 1))
    else
      stats="$(tail -n 1 "$log")"
      echo "[TSAN] PASS $target ($stats)"
      PASSED=$((PASSED + 1))
    fi
  else
    rc=$?
    echo "[TSAN] FAIL $target (exit=$rc)"
    tail -n 25 "$log"
    if grep -qE "ThreadSanitizer:|WARNING: ThreadSanitizer" "$log"; then
      TSAN_WARNINGS=$((TSAN_WARNINGS + 1))
    fi
    FAILED=$((FAILED + 1))
  fi
done

echo "[TSAN] SUMMARY passed=$PASSED/${#TARGETS[@]} failed=$FAILED warnings=$TSAN_WARNINGS"
if [[ "$FAILED" -eq 0 && "$TSAN_WARNINGS" -eq 0 ]]; then
  rm -rf "$OUT_DIR"
else
  echo "[TSAN] logs kept for autopsy: $OUT_DIR"
fi
if [[ "$FAILED" -ne 0 || "$TSAN_WARNINGS" -ne 0 ]]; then
  exit 1
fi
