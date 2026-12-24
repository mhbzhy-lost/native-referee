#!/usr/bin/env bash
# Builds MdeDynamicEngine.xcframework (ios-arm64 + ios-arm64-simulator) from source with the host Xcode
# toolchain and verifies the slices. No CMake, no Xcode project: every TU is compiled directly.
#
#   packaging/build-ios-xcframework.sh --out /tmp/mde-dist [--deployment-target 15.0]
#
# Always builds without a JavaScript engine (MDE_WITH_BUILTIN_QUICKJS=0): the host injects its own runtime
# through the host bridge and the library must export 0 JS_* / _JS_* symbols (the vendored runtime marks
# its API with default visibility, so a built-in engine can never satisfy that invariant).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT=""
DEPLOYMENT_TARGET="15.0"
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2 ;;
    --deployment-target) DEPLOYMENT_TARGET="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
if [ -z "$OUT" ]; then OUT="/tmp/mde-dist"; fi

fail() { echo "  [FAIL] $*" >&2; exit 1; }

command -v xcrun >/dev/null || fail "xcrun not found (Xcode or Command Line Tools required)"
SDK_DEVICE="$(xcrun --sdk iphoneos --show-sdk-path)"
SDK_SIM="$(xcrun --sdk iphonesimulator --show-sdk-path)"
[ -d "$SDK_DEVICE" ] || fail "iphoneos SDK missing"
[ -d "$SDK_SIM" ] || fail "iphonesimulator SDK missing"

WORK="$(mktemp -d /tmp/mde-xcframework.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

CXXFLAGS=(-std=c++20 -O2 -g -fvisibility=hidden -fvisibility-inlines-hidden -Wall -Wextra -Werror)
INCLUDES=(-I"$ROOT/include" -I"$ROOT/vendor/third_party" -I"$ROOT/platforms/ios/include")

DEFINES=(-DMDE_WITH_BUILTIN_QUICKJS=0)

CORE_SOURCES=("$ROOT"/core/src/*.cpp)
OBJC_SOURCES=("$ROOT"/adapters/ios/*.mm "$ROOT/platforms/ios/src/MdeDynamicEngine.mm")

build_slice() {
  local name="$1" target="$2" sdk="$3"
  local dir="$WORK/$name"
  mkdir -p "$dir/obj"
  echo "[ios] compiling $name ($target)"
  local src obj
  for src in "${CORE_SOURCES[@]}"; do
    obj="$dir/obj/core_$(basename "$src").o"
    clang++ "${CXXFLAGS[@]}" "${INCLUDES[@]}" "${DEFINES[@]}" -target "$target" -isysroot "$sdk" -c "$src" -o "$obj"
  done
  for src in "${OBJC_SOURCES[@]}"; do
    obj="$dir/obj/objc_$(basename "$src").o"
    clang++ "${CXXFLAGS[@]}" "${INCLUDES[@]}" "${DEFINES[@]}" -fobjc-arc -target "$target" -isysroot "$sdk" -c "$src" -o "$obj"
  done
  libtool -static -no_warning_for_no_symbols -o "$dir/libMdeDynamicEngine.a" "$dir"/obj/*.o
}

echo "== mde iOS XCFramework =="
build_slice ios-arm64 "arm64-apple-ios${DEPLOYMENT_TARGET}" "$SDK_DEVICE"
build_slice ios-arm64-simulator "arm64-apple-ios${DEPLOYMENT_TARGET}-simulator" "$SDK_SIM"

HEADERS="$WORK/headers"
mkdir -p "$HEADERS"
cp "$ROOT/include/mde/mde_c_api.h" "$ROOT/platforms/ios/include/MdeDynamicEngine.h" "$HEADERS/"
cat > "$HEADERS/module.modulemap" <<'EOF'
module MdeDynamicEngine {
    header "MdeDynamicEngine.h"
    export *
}
module MdeC {
    header "mde_c_api.h"
    export *
}
EOF

NAME="MdeDynamicEngine.xcframework"
rm -rf "$OUT/$NAME"
mkdir -p "$OUT"
xcodebuild -create-xcframework \
  -library "$WORK/ios-arm64/libMdeDynamicEngine.a" -headers "$HEADERS" \
  -library "$WORK/ios-arm64-simulator/libMdeDynamicEngine.a" -headers "$HEADERS" \
  -output "$OUT/$NAME" >/dev/null
codesign --force --sign - "$OUT/$NAME" >/dev/null 2>&1 || fail "codesign failed"

# ---- verification ----
for slice in ios-arm64 ios-arm64-simulator; do
  LIB="$OUT/$NAME/$slice/libMdeDynamicEngine.a"
  [ -f "$LIB" ] || fail "$slice: static library missing"
  INFO="$(lipo -info "$LIB" | awk -F': ' '{print $NF}')"
  [ "$INFO" = "arm64" ] || fail "$slice: lipo -info expected arm64, got '$INFO'"
  MDE_EXPORTS="$(nm -gU "$LIB" | grep -c ' T _mde_' || true)"
  [ "$MDE_EXPORTS" -gt 0 ] || fail "$slice: no _mde_* exports"
  JS_EXPORTS="$(nm -gU "$LIB" | grep -cE ' [TDS] _(JS_|_JS_)' || true)"
  [ "$JS_EXPORTS" = "0" ] || fail "$slice: $JS_EXPORTS JS_* symbols exported"
  SIZE="$(du -k "$LIB" | awk '{print $1}')"
  echo "  [PASS] $slice arm64 ${SIZE}KB mde_exports=$MDE_EXPORTS js_symbols=$JS_EXPORTS"
done
cp "$ROOT/platforms/ios/MdeDynamicEngine.podspec" "$OUT/"
echo "  podspec: $OUT/MdeDynamicEngine.podspec (deployment target $DEPLOYMENT_TARGET)"
echo "[PASS] iOS XCFramework: $OUT/$NAME"
