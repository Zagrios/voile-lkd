#!/bin/bash
# Builds standalone Windows d3d9.dll for both x86_64 (bin/d3d9.dll) and i386 (bin/i386/d3d9.dll).
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
TOOLCHAIN="${LLVM_MINGW_BIN:-/Users/ethan/orca/workspaces/fixyt-ipa/fulmar/wine-media/tools/llvm-mingw/bin}"
STRIP="$TOOLCHAIN/llvm-strip"
OBJDUMP="$TOOLCHAIN/llvm-objdump"

build_arch() {
  local arch="$1"
  local triplet="$2"
  local out_dll="$3"
  local extra_ldflags=("${@:4}")

  local cxx="$TOOLCHAIN/${triplet}-clang++"
  local obj_dir="$DIR/build/obj-${arch}"
  mkdir -p "$obj_dir" "$(dirname "$out_dll")"

  local cxxflags=(
    -std=c++20 -O3 -DNOMINMAX -D_WIN32_WINNT=0x0A00
    -Wno-missing-field-initializers -Wno-unused-parameter -Wno-cast-function-type
    -Wno-unused-private-field -Wno-microsoft-exception-spec -Wno-extern-c-compat
    -Wno-unused-const-variable -Wno-missing-braces -Wno-unknown-pragmas
    -I"$DIR/src" -I"$DIR/util" -I"$DIR/include" -I"$DIR"
  )
  if [[ "$arch" == "i386" ]]; then
    cxxflags+=(-msse4.1)
  fi

  local srcs=(
    "$DIR"/src/*.cpp
    "$DIR/util/log/log.cpp"
    "$DIR/util/log/trace.cpp"
    "$DIR/util/util_string.cpp"
    "$DIR/util/util_md5.cpp"
    "$DIR/util/util_env.cpp"
    "$DIR/util/wsi_monitor_win32.cpp"
    "$DIR/util/wsi_window_win32.cpp"
    "$DIR/util/wsi_platform_win32.cpp"
  )

  local objs=()
  local pids=()
  for src in "${srcs[@]}"; do
    local base
    base="$(basename "$src" .cpp)"
    local obj="$obj_dir/$base.o"
    objs+=("$obj")
    "$cxx" "${cxxflags[@]}" -c "$src" -o "$obj" &
    pids+=($!)
  done

  local fail=0
  for pid in "${pids[@]}"; do
    wait "$pid" || fail=1
  done
  if [[ "$fail" -ne 0 ]]; then
    exit 1
  fi

  "$cxx" -shared -static -Wl,--file-alignment=4096 ${extra_ldflags[@]+"${extra_ldflags[@]}"} \
    "${objs[@]}" "$DIR/src/d3d9.def" \
    -ld3d11 -ldxgi -lgdi32 -luser32 -ladvapi32 -luuid \
    -o "$out_dll"

  "$STRIP" --strip-debug "$out_dll"
  echo "=== Built $arch: $out_dll ==="
  file "$out_dll"
  ls -lh "$out_dll"
  shasum -a 256 "$out_dll"
  if [[ -x "$OBJDUMP" ]]; then
    "$OBJDUMP" -p "$out_dll" | awk '/Export Table/,/^$/'
  fi
}

TARGET="${1:-all}"
case "$TARGET" in
  x86_64) build_arch x86_64 x86_64-w64-mingw32 "$DIR/bin/d3d9.dll" ;;
  i386)   build_arch i386   i686-w64-mingw32   "$DIR/bin/i386/d3d9.dll" -Wl,--kill-at ;;
  all)
    build_arch x86_64 x86_64-w64-mingw32 "$DIR/bin/d3d9.dll"
    build_arch i386   i686-w64-mingw32   "$DIR/bin/i386/d3d9.dll" -Wl,--kill-at
    ;;
  *)
    echo "Usage: $0 [x86_64|i386|all]" >&2
    exit 1
    ;;
esac
