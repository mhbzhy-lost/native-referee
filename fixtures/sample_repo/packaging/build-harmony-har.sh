#!/usr/bin/env bash
# Phase 2D Task 3: cross-compiles libmdenative.so (arm64-v8a) with the HarmonyOS native SDK and stages the
# HAR directory layout. Verifies the AArch64 ELF header, the dynamic napi_module_register reference, and that
# no vendored JavaScript runtime symbol (JS_*) leaks out of the library.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="/tmp/mde-dist"
ABI="arm64-v8a"
SDK=""

usage() { echo "usage: $0 [--out <dir>] [--sdk <openharmony sdk dir>] [--abi arm64-v8a|x86_64]"; }
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2 ;;
    --sdk) SDK="$2"; shift 2 ;;
    --abi) ABI="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

fail() { echo "  [FAIL] $*" >&2; exit 1; }

# SDK auto-discovery validates BOTH the toolchain file and the clang++ driver so an empty or partial
# SDK directory is skipped instead of failing the build.
sdk_usable() { [ -s "$1/native/build/cmake/ohos.toolchain.cmake" ] && [ -x "$1/native/llvm/bin/clang++" ]; }
if [ -z "$SDK" ]; then
  for cand in "${OHOS_NATIVE_HOME:-}" "${DEVECO_SDK_HOME:-}" "/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony" \
              "$HOME/Library/OpenHarmony/Sdk/default/openharmony" "$HOME/Library/Huawei/Sdk/default/openharmony"; do
    [ -n "$cand" ] && [ -d "$cand" ] || continue
    if sdk_usable "$cand"; then SDK="$cand"; break; fi
    if [ "$(basename "$cand")" = "native" ] && sdk_usable "$(dirname "$cand")"; then SDK="$(dirname "$cand")"; break; fi
    echo "  [skip] incomplete SDK $cand (missing ohos.toolchain.cmake or clang++)"
  done
fi
[ -n "$SDK" ] || fail "HarmonyOS SDK not found (pass --sdk or set DEVECO_SDK_HOME)"
sdk_usable "$SDK" || fail "incomplete HarmonyOS SDK at $SDK"

NATIVE="$SDK/native"
TOOLCHAIN="$NATIVE/build/cmake/ohos.toolchain.cmake"
LLVM="$NATIVE/llvm/bin"
NM="$LLVM/llvm-nm"
READELF="$LLVM/llvm-readelf"
command -v cmake >/dev/null || fail "cmake not found"
command -v ninja >/dev/null || fail "ninja not found"
[ -x "$NM" ] && [ -x "$READELF" ] || fail "llvm-nm / llvm-readelf missing in $LLVM"

WORK="$(mktemp -d /tmp/mde-harmony.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

echo "== mde HarmonyOS HAR ($ABI, SDK $(basename "$(dirname "$SDK")")) =="
cmake -S "$ROOT/platforms/harmony/src/main/cpp" -B "$WORK/build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DOHOS_ARCH="$ABI" -DOHOS_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release -Wno-deprecated >/dev/null
ninja -C "$WORK/build" mdenative >/dev/null

SO="$WORK/build/libmdenative.so"
[ -f "$SO" ] || fail "libmdenative.so was not produced"

# --- binary verification -----------------------------------------------------------------------------
file "$SO" | grep -qi 'AArch64' || fail "$SO is not an AArch64 ELF"
READELF_OUT="$("$READELF" -h "$SO")"
printf '%s\n' "$READELF_OUT" | grep -q 'Machine:.*AArch64' || fail "ELF header machine is not AArch64"
DYNSYMS="$("$NM" -D --defined-only "$SO")"
NM_D_OUT="$("$NM" -D "$SO")"
NAPI_REF="$(printf '%s\n' "$NM_D_OUT" | grep -c ' U napi_module_register' || true)"
[ "$NAPI_REF" -gt 0 ] || fail "no dynamic napi_module_register reference"
JS_SYMBOLS="$(printf '%s\n' "$DYNSYMS" | grep -c ' JS_' || true)"
CXX_LEAKS="$(printf '%s\n' "$DYNSYMS" | grep -c ' _Z' || true)"
[ "$CXX_LEAKS" = "0" ] || fail "$CXX_LEAKS C++ stdlib symbols leaked (_Z*)"
[ "$JS_SYMBOLS" = "0" ] || fail "$JS_SYMBOLS JS_* symbols exported"
MDE_EXPORTS="$(printf '%s\n' "$DYNSYMS" | grep -c ' T mde_' || true)"
[ "$MDE_EXPORTS" -ge 56 ] || fail "expected >= 56 dynamic mde_* exports, got $MDE_EXPORTS"
printf '%s\n' "$DYNSYMS" | grep -q ' T mde_engine_handle_set_js_runtime_port$' || fail "mde_engine_handle_set_js_runtime_port not dynamically exported"
printf '%s\n' "$DYNSYMS" | grep -q ' T mde_napi_module_init$' || fail "mde_napi_module_init not dynamically exported"
if printf '%s\n' "$DYNSYMS" | grep -q ' T mde_test_'; then fail "mde_test_* leaked into dynamic exports"; fi
if printf '%s\n' "$DYNSYMS" | grep -q ' T mde_napi_register_exports$'; then fail "mde_napi_register_exports leaked into dynamic exports"; fi
SIZE=$(du -k "$SO" | cut -f1)

# --- HAR staging -------------------------------------------------------------------------------------
DIST="$OUT/mde-harmony"
rm -rf "$DIST"
mkdir -p "$DIST/libs/$ABI" "$DIST/ets" "$DIST/types/libmdenative"
cp "$SO" "$DIST/libs/$ABI/libmdenative.so"
cp "$ROOT/platforms/harmony/oh-package.json5" "$ROOT/platforms/harmony/Index.ets" "$DIST/"
# Staged HAR ships prebuilt libs/<abi>/libmdenative.so without C++ sources: omit externalNativeOptions.
cat > "$DIST/build-profile.json5" <<'EOF'
{
  "compatibleSdkVersion": 12,
  "runtimeOS": "HarmonyOS",
  "apiType": "stageMode",
  "buildOption": {},
  "buildModeSet": [{ "name": "debug" }, { "name": "release" }],
  "targets": [
    { "name": "default" },
    { "name": "ohosTest" }
  ]
}
EOF
cp "$ROOT/platforms/harmony/ets/MdeDynamicEngine.ets" "$DIST/ets/"
cp "$ROOT/platforms/harmony/types/libmdenative/Index.d.ts" "$DIST/types/libmdenative/"
cp "$ROOT/include/mde/mde_c_api.h" "$DIST/types/libmdenative/mde_c_api.h"

for required in "libs/$ABI/libmdenative.so" oh-package.json5 build-profile.json5 Index.ets \
                ets/MdeDynamicEngine.ets types/libmdenative/Index.d.ts; do
  [ -s "$DIST/$required" ] || fail "HAR layout incomplete: $required"
done
grep -q '"compatibleSdkVersion": *12' "$DIST/build-profile.json5" || fail "build-profile.json5 lacks compatibleSdkVersion 12"

echo "  [PASS] $ABI AArch64 ${SIZE}KB mde_exports=$MDE_EXPORTS cxx_leaks=$CXX_LEAKS napi_module_register_refs=$NAPI_REF js_symbols=$JS_SYMBOLS"
echo "  [PASS] mde-harmony HAR layout (libs/$ABI, ets, types, oh-package.json5)"
echo "[PASS] HarmonyOS HAR: $DIST"
