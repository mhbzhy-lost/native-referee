#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${MDE_COMPAT_OUT:-$REPO_ROOT/.harness/build/compat-smoke}"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/obj" "$OUT_DIR/qjs"

CC="${CC:-clang}"
CXX="${CXX:-clang++}"

QJS_DIR="$REPO_ROOT/vendor/third_party/quickjs"
mkdir -p "$OUT_DIR/qjs_inc"
cp "$QJS_DIR/quickjs.h" "$OUT_DIR/qjs_inc/"
QJS_CFLAGS=(-O1 -g -D_GNU_SOURCE -DCONFIG_VERSION=\"2025-04-26\" -I "$QJS_DIR")
QJS_OBJS=()
echo "[COMPAT-SMOKE] compiling external mock Legacy (QuickJS C API)..."
for src in quickjs.c libregexp.c libunicode.c cutils.c dtoa.c; do
  obj="$OUT_DIR/qjs/${src%.c}.o"
  "$CC" "${QJS_CFLAGS[@]}" -Wno-unused-parameter -Wno-implicit-fallthrough -Wno-sign-compare \
    -c "$QJS_DIR/$src" -o "$obj"
  QJS_OBJS+=("$obj")
done
ar rcs "$OUT_DIR/libmock_legacy.a" "${QJS_OBJS[@]}"

CXXFLAGS=(
  -std=c++20 -g -O1 -fsanitize=address -fno-omit-frame-pointer
  -Wall -Wextra -Werror
  -DMDE_WITH_BUILTIN_QUICKJS=0
  -I "$REPO_ROOT/include"
  -I "$REPO_ROOT/vendor/third_party"
  -I "$REPO_ROOT/compat/public"
  -I "$REPO_ROOT/compat/private"
  -I "$REPO_ROOT/compat/src"
  -I "$REPO_ROOT/compat/tests/shims"
  -I "$OUT_DIR/qjs_inc"
)

echo "[COMPAT-SMOKE] compiling core/src/*.cpp (MDE_WITH_BUILTIN_QUICKJS=0)..."
CORE_OBJS=()
for src in "$REPO_ROOT"/core/src/*.cpp; do
  obj="$OUT_DIR/obj/core_$(basename "$src" .cpp).o"
  "$CXX" "${CXXFLAGS[@]}" -c "$src" -o "$obj"
  CORE_OBJS+=("$obj")
done

echo "[COMPAT-SMOKE] compiling compat/src/*.cpp..."
COMPAT_OBJS=()
for src in "$REPO_ROOT"/compat/src/*.cpp; do
  obj="$OUT_DIR/obj/compat_$(basename "$src" .cpp).o"
  "$CXX" "${CXXFLAGS[@]}" -Wno-unused-parameter -Wno-delete-non-abstract-non-virtual-dtor -c "$src" -o "$obj"
  COMPAT_OBJS+=("$obj")
done

BIN="$OUT_DIR/compat_smoke_test"
echo "[COMPAT-SMOKE] linking compat_smoke_test..."
"$CXX" "${CXXFLAGS[@]}" "${CORE_OBJS[@]}" "${COMPAT_OBJS[@]}" \
  "$REPO_ROOT/compat/tests/compat_smoke_test.cpp" \
  "$OUT_DIR/libmock_legacy.a" -lm -lpthread -o "$BIN"

if [[ "$(uname -s)" == "Darwin" ]]; then
  codesign --force --sign - "$BIN" >/dev/null 2>&1 || true
fi

"$BIN"
rm -rf "$OUT_DIR"
echo "[COMPAT-SMOKE] DONE"
