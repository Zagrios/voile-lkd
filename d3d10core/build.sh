#!/usr/bin/env bash
# Builds standalone Windows d3d10core.dll for both x86_64 (bin/d3d10core.dll) and i386 (bin/i386/d3d10core.dll).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
TOOLCHAIN_BIN="${LLVM_MINGW_BIN:-/Users/ethan/orca/workspaces/fixyt-ipa/fulmar/wine-media/tools/llvm-mingw/bin}"
OBJDUMP="$TOOLCHAIN_BIN/llvm-objdump"

build_arch() {
  local arch="$1"
  local triplet="$2"
  local out_dll="$3"
  local extra_ldflags=("${@:4}")

  local cxx="$TOOLCHAIN_BIN/${triplet}-clang++"
  if [[ ! -x "$cxx" ]]; then
    echo "error: llvm-mingw not found at $cxx" >&2
    exit 1
  fi

  mkdir -p "$(dirname "$out_dll")"
  "$cxx" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
    -shared -static -static-libgcc -static-libstdc++ \
    ${extra_ldflags[@]+"${extra_ldflags[@]}"} \
    -I"$SCRIPT_DIR" \
    "$SCRIPT_DIR/d3d10core_device.cpp" \
    "$SCRIPT_DIR/d3d10core.def" \
    -o "$out_dll" \
    -ld3d11 -ldxgi -luuid -lole32 -lkernel32 \
    -Wl,--strip-all

  echo "=== Built $arch: $out_dll ($(stat -f%z "$out_dll") bytes) ==="
  file "$out_dll"
  shasum -a 256 "$out_dll"
  if [[ -x "$OBJDUMP" ]]; then
    "$OBJDUMP" -p "$out_dll" | awk '/Export Table/,/^$/'
  fi
}

TARGET="${1:-all}"
case "$TARGET" in
  x86_64) build_arch x86_64 x86_64-w64-mingw32 "$SCRIPT_DIR/bin/d3d10core.dll" ;;
  i386)   build_arch i386   i686-w64-mingw32   "$SCRIPT_DIR/bin/i386/d3d10core.dll" -Wl,--kill-at ;;
  all)
    build_arch x86_64 x86_64-w64-mingw32 "$SCRIPT_DIR/bin/d3d10core.dll"
    build_arch i386   i686-w64-mingw32   "$SCRIPT_DIR/bin/i386/d3d10core.dll" -Wl,--kill-at
    ;;
  *)
    echo "Usage: $0 [x86_64|i386|all]" >&2
    exit 1
    ;;
esac
