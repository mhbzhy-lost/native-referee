#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${MDE_TSAN_OUT:-$REPO_ROOT/.harness/build/tsan}"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/obj"

CXX="${CXX:-clang++}"
COMMON_FLAGS=(
  -std=c++20 -g -O1 -fsanitize=thread -fno-omit-frame-pointer
  -Wall -Wextra -Werror
  -DMDE_WITH_BUILTIN_QUICKJS=0 -DMDE_TEST_ALLOC_COUNTERS=1
  -I "$REPO_ROOT/include" -I "$REPO_ROOT/vendor/third_party" -I "$REPO_ROOT/harness/include"
)

echo "[TSAN] compiling core/src/*.cpp (MDE_WITH_BUILTIN_QUICKJS=0)..."
CORE_OBJS=()
for src in "$REPO_ROOT"/core/src/*.cpp; do
  name="$(basename "$src" .cpp)"
  obj="$OUT_DIR/obj/${name}.o"
  "$CXX" "${COMMON_FLAGS[@]}" -c "$src" -o "$obj"
  CORE_OBJS+=("$obj")
done

TARGETS=(
  "engine_concurrency_test:spec/vectors/chassis_smoke_vectors.json"
  "artifact_loader_test:spec/vectors/chassis_smoke_vectors.json"
  "background_refresh_test:spec/vectors/chassis_smoke_vectors.json"
  "observability_test:spec/vectors/chassis_smoke_vectors.json"
  "engine_stateful_fuzz_test:spec/vectors/chassis_smoke_vectors.json"
  "external_runtime_e2e_test:spec/vectors/chassis_smoke_vectors.json"
  "engine_pump_test:spec/vectors/chassis_smoke_vectors.json"
  "engine_actor_test:spec/vectors/phase2a_engine_vectors.json"
)

PASSED=0
FAILED=0
TSAN_WARNINGS=0

for entry in "${TARGETS[@]}"; do
  target="${entry%%:*}"
  vectors="${entry#*:}"
  bin="$OUT_DIR/$target"
  echo "[TSAN] build $target"
  "$CXX" "${COMMON_FLAGS[@]}" "${CORE_OBJS[@]}" "$REPO_ROOT/tests/core/${target}.cpp" -o "$bin"
  if [[ "$(uname -s)" == "Darwin" ]]; then
    codesign --force --sign - "$bin" >/dev/null 2>&1
  fi
  log="$OUT_DIR/${target}.log"
  if TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" "$bin" "$REPO_ROOT/$vectors" >"$log" 2>&1; then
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
