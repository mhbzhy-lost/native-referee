#!/usr/bin/env bash
# Cross-compiles libs/arm64-v8a/libmdenative.so with the Android NDK toolchain file, wraps the Java facade
# into mde-android.jar with the host JDK (javac -Werror) and verifies both artifacts.
#
#   packaging/build-android-ndk.sh --out /tmp/mde-dist [--ndk <dir>] [--abi arm64-v8a] [--api 24]
#
# NDK auto-discovery validates BOTH source.properties and build/cmake/android.toolchain.cmake so a broken
# or empty NDK directory (e.g. an interrupted SDK Manager download) is skipped instead of failing the build.
# Always builds without a JavaScript engine (MDE_WITH_BUILTIN_QUICKJS=0): the host injects its own runtime
# through the host bridge and the library must export 0 JS_* symbols.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT=""
NDK=""
ABI="arm64-v8a"
API="24"
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2 ;;
    --ndk) NDK="$2"; shift 2 ;;
    --abi) ABI="$2"; shift 2 ;;
    --api) API="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
if [ -z "$OUT" ]; then OUT="/tmp/mde-dist"; fi

fail() { echo "  [FAIL] $*" >&2; exit 1; }

ndk_usable() { [ -s "$1/source.properties" ] && [ -s "$1/build/cmake/android.toolchain.cmake" ]; }

if [ -z "$NDK" ]; then
  NDK="${ANDROID_NDK_HOME:-}"
  if [ -z "$NDK" ] || ! ndk_usable "$NDK"; then
    NDK=""
    SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}"
    best=""
    for cand in "$SDK"/ndk/*/ ; do
      [ -d "$cand" ] || continue
      if ndk_usable "$cand"; then
        cand="${cand%/}"
        if [ -z "$best" ] || [ "$(basename "$cand")" \> "$(basename "$best")" ]; then best="$cand"; fi
      else
        echo "  [skip] incomplete NDK $(basename "${cand%/}") (missing source.properties or android.toolchain.cmake)"
      fi
    done
    NDK="$best"
  fi
fi
[ -n "$NDK" ] && ndk_usable "$NDK" || fail "no usable Android NDK found (pass --ndk <dir>)"
command -v cmake >/dev/null || fail "cmake not found"
command -v ninja >/dev/null || fail "ninja not found"
command -v javac >/dev/null || fail "javac not found (JDK 8+ required)"

WORK="$(mktemp -d /tmp/mde-android.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

echo "== mde Android NDK ($ABI, API $API, NDK $(basename "$NDK")) =="

cmake -S "$ROOT/platforms/android" -B "$WORK/build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-$API" -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release >/dev/null
ninja -C "$WORK/build" mdenative >/dev/null

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
DIST="$OUT/mde-android"
rm -rf "$DIST"
mkdir -p "$DIST/libs/$ABI" "$DIST/classes/mde"
cp "$WORK/build/libmdenative.so" "$DIST/libs/$ABI/"

# ---- Java facade jar (host JDK 8: javac -Werror, no --release) ----
javac -Werror -d "$DIST/classes" "$ROOT"/platforms/android/java/mde/*.java
(cd "$DIST/classes" && jar cf "$DIST/mde-android.jar" mde)
rm -rf "$DIST/classes"
cp "$ROOT/platforms/android/build.gradle" "$ROOT/platforms/android/consumer-rules.pro" "$DIST/"
mkdir -p "$DIST/src/main"
cp "$ROOT/platforms/android/src/main/AndroidManifest.xml" "$DIST/src/main/"

# ---- verification ----
SO="$DIST/libs/$ABI/libmdenative.so"
NM=""
for nm_cand in "$NDK"/toolchains/llvm/prebuilt/*/bin/llvm-nm; do
  [ -x "$nm_cand" ] && { NM="$nm_cand"; break; }
done
[ -n "$NM" ] || fail "llvm-nm not found under $NDK"
MACHINE="$(file "$SO" | grep -ci 'aarch64' || true)"
  [ "$MACHINE" = "1" ] || fail "libmdenative.so is not an AArch64 ELF"
for sym in Java_mde_NativeEngine_createEngineHandle Java_mde_NativeEngine_lastFallbackReason \
           Java_mde_NativeEngine_triggerBackgroundRefresh; do
  "$NM" -D --defined-only "$SO" | grep -q " $sym\$" || fail "missing JNI export $sym"
done
JS_SYMBOLS="$("$NM" -D --defined-only "$SO" | grep -c ' JS_' || true)"
  [ "$JS_SYMBOLS" = "0" ] || fail "$JS_SYMBOLS JS_* symbols exported"
CXX_LEAKS="$("$NM" -D --defined-only "$SO" | grep -c ' _Z' || true)"
  [ "$CXX_LEAKS" = "0" ] || fail "$CXX_LEAKS C++ stdlib symbols leaked (_Z*)"
JNI_EXPORTS="$("$NM" -D --defined-only "$SO" | grep -c ' T Java_mde_NativeEngine_' || true)"
MDE_EXPORTS="$("$NM" -D --defined-only "$SO" | grep -c ' T mde_' || true)"
  [ "$MDE_EXPORTS" -gt 0 ] || fail "no mde_* exports"
SIZE="$(du -k "$SO" | awk '{print $1}')"
JAR_CLASSES="$(jar tf "$DIST/mde-android.jar" | grep -c '\.class$' || true)"
  [ "$JAR_CLASSES" -gt 0 ] || fail "mde-android.jar is empty"
echo "  [PASS] $ABI AArch64 ${SIZE}KB jni_exports=$JNI_EXPORTS mde_exports=$MDE_EXPORTS js_symbols=$JS_SYMBOLS cxx_leaks=$CXX_LEAKS"
echo "  [PASS] mde-android.jar classes=$JAR_CLASSES (javac -Werror)"
echo "[PASS] Android NDK: $DIST"
