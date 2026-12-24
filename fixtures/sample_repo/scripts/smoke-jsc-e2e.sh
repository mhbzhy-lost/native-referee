#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${MDE_JSC_OUT:-$REPO_ROOT/.harness/build/jsc-smoke}"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/obj"

CXX="${CXX:-clang++}"
FLAGS=(
  -std=c++20 -g -O1 -fsanitize=address -fno-omit-frame-pointer
  -Wall -Wextra -Werror
  -DMDE_WITH_BUILTIN_QUICKJS=0 -DMDE_TEST_ALLOC_COUNTERS=1
  -I "$REPO_ROOT/include" -I "$REPO_ROOT/vendor/third_party" -I "$REPO_ROOT/examples/ios_jsc_runtime"
)

echo "[JSC-SMOKE] compiling all core/src/*.cpp (MDE_WITH_BUILTIN_QUICKJS=0)..."
OBJS=()
for src in "$REPO_ROOT"/core/src/*.cpp; do
  obj="$OUT_DIR/obj/$(basename "$src" .cpp).o"
  "$CXX" "${FLAGS[@]}" -c "$src" -o "$obj"
  OBJS+=("$obj")
done

BIN="$OUT_DIR/smoke"
echo "[JSC-SMOKE] compiling examples/ios_jsc_runtime/*.mm + linking JavaScriptCore..."
"$CXX" "${FLAGS[@]}" -fobjc-arc "${OBJS[@]}" \
  "$REPO_ROOT/examples/ios_jsc_runtime/mde_jsc_runtime.mm" \
  "$REPO_ROOT/examples/ios_jsc_runtime/mde_jsc_smoke_main.mm" \
  -framework JavaScriptCore -framework Foundation \
  -o "$BIN"
codesign --force --sign - "$BIN" >/dev/null 2>&1

echo "[JSC-SMOKE] checking Mach-O QuickJS symbol isolation..."
if nm -gU "$BIN" | grep -E ' [TDS] _(JS_|_JS_)'; then
  echo "[JSC-SMOKE] FAIL: QuickJS symbols leaked into binary" >&2
  rm -rf "$OUT_DIR"
  exit 1
fi
echo "[JSC-SMOKE] mach-o js_symbols=0"

"$BIN" normal
"$BIN" wedged

rm -rf "$OUT_DIR"
echo "[JSC-SMOKE] PASS"
