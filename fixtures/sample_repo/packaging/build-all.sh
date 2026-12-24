#!/usr/bin/env bash
# Phase 2D Task 4: builds the three cross-platform SDK packages from source and verifies each binary.
#
#   packaging/build-all.sh --out /tmp/mde-dist [--only ios|android|harmony] [--skip-missing]
#
# Every platform script re-verifies its own artifact (architecture, expected exports, 0 JS_* symbols) and
# fails the whole run on the first broken package. --skip-missing turns a missing vendor toolchain into a
# clearly labelled [SKIP] instead of a failure (useful on CI runners that only carry one SDK).
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="/tmp/mde-dist"
ONLY=""
SKIP_MISSING=0

while [ $# -gt 0 ]; do
  case "$1" in
    --out) [ $# -ge 2 ] || { echo "missing value for --out" >&2; exit 2; }; OUT="$2"; shift 2 ;;
    --only) [ $# -ge 2 ] || { echo "missing value for --only" >&2; exit 2; }; ONLY="$2"; shift 2 ;;
    --skip-missing) SKIP_MISSING=1; shift ;;
    -h|--help) sed -n '2,8p' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; sed -n '2,8p' "${BASH_SOURCE[0]}" >&2; exit 2 ;;
  esac
done

if [ -n "$ONLY" ]; then
  case "$ONLY" in
    ios|android|harmony) ;;
    *) echo "invalid --only value: $ONLY (expected ios|android|harmony)" >&2; exit 2 ;;
  esac
fi

want() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]; }

has_android_toolchain() {
  command -v cmake >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1 && command -v javac >/dev/null 2>&1 || return 1
  for cand in "${ANDROID_NDK_HOME:-}" "${ANDROID_HOME:-$HOME/Library/Android/sdk}"/ndk/*; do
    [ -s "$cand/source.properties" ] && [ -s "$cand/build/cmake/android.toolchain.cmake" ] && return 0
  done
  return 1
}

has_harmony_toolchain() {
  command -v cmake >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1 || return 1
  for cand in "${OHOS_NATIVE_HOME:-}" "${DEVECO_SDK_HOME:-}" "/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony" \
              "$HOME/Library/OpenHarmony/Sdk/default/openharmony" "$HOME/Library/Huawei/Sdk/default/openharmony"; do
    [ -n "$cand" ] && [ -d "$cand" ] || continue
    [ -s "$cand/native/build/cmake/ohos.toolchain.cmake" ] && [ -x "$cand/native/llvm/bin/clang++" ] && return 0
    [ "$(basename "$cand")" = "native" ] && [ -s "$cand/build/cmake/ohos.toolchain.cmake" ] && [ -x "$cand/llvm/bin/clang++" ] && return 0
  done
  return 1
}

echo "== mde tri-platform SDK build (out: $OUT) =="
STATUS=0

run_platform() {
  local name="$1" script="$2" probe="$3"
  shift 3
  want "$name" || return 0
  if ! $probe >/dev/null 2>&1; then
    if [ "$SKIP_MISSING" = "1" ]; then echo "  [SKIP] $name: toolchain missing"; return 0; fi
    echo "  [FAIL] $name: toolchain missing"; STATUS=1; return 0
  fi
  if "$ROOT/packaging/$script" --out "$OUT" "$@"; then
    echo "  [PASS] $name"
  else
    echo "  [FAIL] $name (see log above)"; STATUS=1
  fi
}

run_platform ios build-ios-xcframework.sh "xcrun --sdk iphoneos --show-sdk-path"
run_platform android build-android-ndk.sh "has_android_toolchain"
run_platform harmony build-harmony-har.sh "has_harmony_toolchain"

echo
echo "== mde SDK dist tree =="
find "$OUT" -maxdepth 3 \( -name '*.xcframework' -o -name '*.jar' -o -name '*.so' -o -name 'oh-package.json5' \) -print 2>/dev/null | sort

if [ "$STATUS" = "0" ]; then
  echo "[PASS] tri-platform SDK: ios + android + harmony"
else
  echo "[FAIL] tri-platform SDK: one or more platforms failed" >&2
  exit 1
fi
